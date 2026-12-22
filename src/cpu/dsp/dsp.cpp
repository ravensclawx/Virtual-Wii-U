#include "debug/switches.h"
#include "host/platform.h"
#include "cpu/dsp/dsp.h"
#include <algorithm>
#include <cstdlib>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace console {

namespace {
enum : uint32_t {
    AR0 = 0, IX0 = 4, WR0 = 8, ST0 = 12, ACH0 = 16, CR = 18, SR = 19,
    PRODL = 20, PRODM = 21, PRODH = 22, PRODM2 = 23,
    AXL0 = 24, AXL1 = 25, AXH0 = 26, AXH1 = 27, ACL0 = 28, ACL1 = 29, ACM0 = 30, ACM1 = 31,
};
enum : uint16_t {
    SR_C = 1, SR_O = 2, SR_Z = 4, SR_S = 8, SR_S32 = 0x10, SR_TB = 0x20, SR_LZ = 0x40, SR_OS = 0x80,
    SR_IE = 0x200, SR_EIE = 0x800, SR_AM = 0x2000, SR_SXM = 0x4000, SR_SU = 0x8000,
};
inline int64_t Sext40(int64_t v) { return (v << 24) >> 24; }
} // namespace

static std::atomic<int> g_audArmed{0};
void AudEvent(const char* what, uint32_t a, uint32_t b) {
    if (g_audArmed.load(std::memory_order_relaxed) <= 0) return;
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    std::printf("[AUDLOG] %s %08x %08x\n", what, a, b);
}

DspCore::DspCore() : iram_(0x1000, 0), dram_(0x10000, 0) {
    LoadCoefficientRom(0x3000);
    thread_ = std::thread([this]() { ThreadMain(); });
}

DspCore::~DspCore() {
    // A busy DSP only yields its lock between bursts when a waiter
    // announces itself. Shutdown must join that queue like reset does.
    { Guard g(*this); quit_ = true; }
    if (thread_.joinable()) thread_.join();
}

void DspCore::SetHalted(bool halted) { Guard g(*this); halted_ = halted; }

// The DSP's own host thread: runs the program in short bursts while it has work, sleeps while it waits
// for mail or is stopped. Conversations with the CPU are handshakes (mail, interrupt), so the two sides
// need no cycle-level lockstep.
void DspCore::ThreadMain() {
    host::SetThreadInteractive();
    JitInit();
    std::unique_lock<std::mutex> lk(mu_);
    bool quickReply = false;
    for (;;) {
        if (!running_ || halted_) {
            // Start, resume and shutdown are all signalled under mu_.
            cv_.wait(lk, [&]() { return quit_ || (running_ && !halted_); });
        } else if (idle_) {
            // Only spin briefly after real work. A timeout rechecks the
            // lock-free mailboxes but must not start another spin cycle.
            if (quickReply) {
                lk.unlock();
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(40);
                while (idle_.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < until)
                    std::this_thread::yield();
                lk.lock();
            }
            if (idle_) cv_.wait_for(lk, std::chrono::microseconds(200),
                                    [&]() { return quit_ || !idle_ || halted_ || !running_; });
            idle_ = false;
            idleSpins_ = 0;
        }
        quickReply = working_.load(std::memory_order_relaxed);
        if (quit_) return;
        if (!running_ || halted_) continue;
        const auto t0 = std::chrono::steady_clock::now();
        int i = 0;
        if (jit_ && !trace) i = int(JitRun(2048));
        else for (; i < 512 && running_ && !halted_; i++) {
            if (pendingExc_) CheckExceptions();
            if (idle_) break;
            Step();
        }
        busyNanos += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        stepsRun += uint64_t(i);
        if (waiters_.load(std::memory_order_relaxed)) {
            lk.unlock();
            while (waiters_.load(std::memory_order_relaxed)) std::this_thread::yield();
            lk.lock();
        }
    }
}

// The chip has a coefficient ROM in data space (0x3000 on this board) that the audio program's rate
// converter reads: three tables of 128 phases x 4 taps, signed Q15, each phase summing to 0x8000. Taps
// are ordered oldest sample first, and the output position lies between the 2nd and 3rd sample. The
// tables here are computed (cubic for ratios up to 1, windowed-sinc low-pass for the two downsampling
// ranges); they are equivalents, not copies of the original ROM.
void DspCore::LoadCoefficientRom(uint16_t base) {
    const double pi = 3.14159265358979323846;
    for (int table = 0; table < 3; table++) {
        const double cutoff = table == 0 ? 1.0 : table == 1 ? 0.75 : 0.5;
        for (int phase = 0; phase < 128; phase++) {
            const double p = phase / 128.0;
            double w[4];
            if (table == 0) {
                w[0] = (-p * p * p + 2 * p * p - p) / 2;
                w[1] = (3 * p * p * p - 5 * p * p + 2) / 2;
                w[2] = (-3 * p * p * p + 4 * p * p + p) / 2;
                w[3] = (p * p * p - p * p) / 2;
            } else {
                double sum = 0;
                for (int k = 0; k < 4; k++) {
                    const double x = (k - 1) - p; // distance from the output position, in input samples
                    const double sinc = x == 0 ? 1.0 : std::sin(pi * cutoff * x) / (pi * cutoff * x);
                    const double window = 0.5 + 0.5 * std::cos(pi * x / 2.0);
                    w[k] = sinc * (std::fabs(x) < 2.0 ? window : 0.0);
                    sum += w[k];
                }
                for (double& v : w) v /= sum;
            }
            int q[4], total = 0, biggest = 0;
            for (int k = 0; k < 4; k++) { q[k] = int(std::lround(w[k] * 32768.0)); total += q[k]; if (q[k] > q[biggest]) biggest = k; }
            q[biggest] += 0x8000 - total;
            if (q[biggest] > 0x7FFF) q[biggest] = 0x7FFF;
            for (int k = 0; k < 4; k++) dram_[base + table * 0x200 + phase * 4 + k] = uint16_t(int16_t(q[k]));
        }
    }
}

void DspCore::Reset() { Guard g(*this); ResetLocked(); }

void DspCore::ResetLocked() {
    std::memset(r_, 0, sizeof(r_));
    for (int i = 0; i < 4; i++) r_[WR0 + i] = 0xFFFF;
    r_[SR] = 0;
    std::memset(sp_, 0, sizeof(sp_));
    { // the audio output stream belongs to the board, not to the program: it survives a DSP reset
        static const uint8_t keep[8] = { 0xC8, 0xBD, 0xD0, 0xFA, 0xEE, 0xBF, 0xBE, 0xCA };
        uint16_t saved[8];
        for (int i = 0; i < 8; i++) saved[i] = hw_[keep[i]];
        std::memset(hw_, 0, sizeof(hw_));
        for (int i = 0; i < 8; i++) hw_[keep[i]] = saved[i];
    }
    pc_ = 0;
    cmb_ = 0;
    dmb_ = 0;
    pendingExc_ = 0;
    running_ = false;
    idle_ = false;
    idleSpins_ = 0;
}

void DspCore::RomEntry(uint16_t target) {
    if (target == 0x8085u) {
        // ROM service used by the output program when an application takes over audio: copy data memory
        // to main memory (address in $ax0, DSP address in $ax1.h, length in words in $ax1.l). The
        // application reads the shared-buffer description from it.
        const uint32_t addr = (uint32_t(r_[AXH0]) << 16) | r_[AXL0];
        const uint32_t from = r_[AXH1], words = r_[AXL1];
        uint8_t* p = mem ? mem(addr, words * 2u) : nullptr;
        if (trace) std::printf("[DSP] ROM copy-out: dram %04x +%x words -> %08x%s\n", from, words, addr, p ? "" : " (unmapped)");
        for (uint32_t i = 0; p && i < words; i++) {
            const uint16_t v = dram_[(from + i) & 0xFFFFu];
            p[i * 2] = uint8_t(v >> 8);
            p[i * 2 + 1] = uint8_t(v);
        }
        return;
    }
    // Anything else re-enters the boot ROM, which waits for the next 80F3xxxx task description (host side).
    if (trace) std::printf("[DSP] back to ROM (%04x)\n", target);
    running_ = false;
}

void DspCore::StartTask(const uint8_t* iram, uint32_t iramBytes, uint32_t iramAddr,
                        const uint8_t* dram, uint32_t dramBytes, uint32_t dramAddr, uint16_t startPc, bool wiiMode) {
    Guard g(*this);
    for (uint32_t i = 0; iram && i + 1 < iramBytes; i += 2) {
        uint32_t a = iramAddr + i / 2;
        if (a < iram_.size()) iram_[a] = uint16_t((iram[i] << 8) | iram[i + 1]);
    }
    for (uint32_t i = 0; dram && i + 1 < dramBytes; i += 2) {
        uint32_t a = dramAddr + i / 2;
        if (a < 0xFF00u) dram_[a] = uint16_t((dram[i] << 8) | dram[i + 1]);
    }
    // Wii DSP programs read the rate converter tables immediately above 4K words
    // of data RAM. On Latte that region is still writable RAM.
    LoadCoefficientRom(wiiMode ? 0x1000 : 0x3000);
    if (startPc >= 0x8000u) { running_ = false; return; }
    for (int i = 0; i < 4; i++) r_[WR0 + i] = 0xFFFF;
    std::memset(sp_, 0, sizeof(sp_));
    pendingExc_ = 0;
    pc_ = startPc;
    logBudget_ = 40;   // the first mails and interrupts of every program are logged
    std::printf("[DSP] program started at %04x (%u code bytes to %04x, %u data bytes to %04x)\n", startPc, iramBytes, iramAddr, dramBytes, dramAddr);
    jitFlush_ = true;
    running_ = true;
    working_ = true;
    idle_ = false;
    idleSpins_ = 0;
}

// ---------------------------------------------------------------- registers and memory

int64_t DspCore::Acc(int i) const {
    return (int64_t(int8_t(r_[ACH0 + i])) << 32) | (uint64_t(r_[ACM0 + i]) << 16) | r_[ACL0 + i];
}
void DspCore::SetAcc(int i, int64_t v) {
    r_[ACL0 + i] = uint16_t(v);
    r_[ACM0 + i] = uint16_t(v >> 16);
    r_[ACH0 + i] = uint16_t(int16_t(int8_t(v >> 32)));
}
int64_t DspCore::Prod() const {
    int64_t v = int64_t(int8_t(r_[PRODH])) << 32;
    v += r_[PRODL];
    v += int64_t(r_[PRODM]) << 16;
    v += int64_t(r_[PRODM2]) << 16;
    return Sext40(v);
}
int64_t DspCore::ProdRound() const {
    int64_t p = Prod();
    if (p & 0x10000) p = (p + 0x8000) & ~int64_t(0xFFFF);
    else p = (p + 0x7FFF) & ~int64_t(0xFFFF);
    return p;
}
void DspCore::SetProd(int64_t v) {
    r_[PRODL] = uint16_t(v);
    r_[PRODM] = uint16_t(v >> 16);
    r_[PRODH] = uint16_t(uint8_t(v >> 32));
    r_[PRODM2] = 0;
}
int64_t DspCore::Mul(uint16_t a, uint16_t b, int sign) {
    int64_t p;
    if (sign == 1 && (r_[SR] & SR_SU)) p = int64_t(uint32_t(a) * uint32_t(b));
    else if (sign == 2 && (r_[SR] & SR_SU)) p = int64_t(a) * int64_t(int16_t(b));
    else p = int64_t(int16_t(a)) * int64_t(int16_t(b));
    if (!(r_[SR] & SR_AM)) p *= 2;
    return p;
}

uint16_t DspCore::ReadReg(uint32_t reg) {
    if (reg >= ST0 && reg < ST0 + 4) return Pop(int(reg - ST0));
    return r_[reg];
}
uint16_t DspCore::ReadRegSat(uint32_t reg) {
    if ((reg == ACM0 || reg == ACM1) && (r_[SR] & SR_SXM)) {
        int64_t a = Acc(int(reg - ACM0));
        if (a != int64_t(int32_t(a))) return a > 0 ? 0x7FFF : 0x8000;
        return r_[reg];
    }
    return ReadReg(reg);
}
void DspCore::WriteReg(uint32_t reg, uint16_t v) {
    if (reg >= ST0 && reg < ST0 + 4) { Push(int(reg - ST0), v); return; }
    if (reg == ACH0 || reg == ACH0 + 1) { r_[reg] = uint16_t(int16_t(int8_t(v))); return; }
    if (reg == CR) { r_[reg] = v & 0xFF; return; }
    if (reg == PRODH) { r_[reg] = v & 0xFF; return; }
    r_[reg] = v;
}
void DspCore::ExtendAcc(uint32_t reg) {
    if ((reg == ACM0 || reg == ACM1) && (r_[SR] & SR_SXM)) {
        int i = int(reg - ACM0);
        r_[ACH0 + i] = (r_[reg] & 0x8000) ? 0xFFFF : 0x0000;
        r_[ACL0 + i] = 0;
    }
}

uint16_t DspCore::DRead(uint16_t addr) {
    if (addr >= 0xFF00u) return HwRead(addr);
    return dram_[addr];
}
void DspCore::DWrite(uint16_t addr, uint16_t v) {
    if (addr >= 0xFF00u) { HwWrite(addr, v); return; }
    if (trace && v != 0 && probeOn_) { // which routines write non-zero data, and to which 256-word page
        uint32_t key = (uint32_t(pc_) << 8) | (addr >> 8);
        for (auto& e : probe_) { if (e.key == key || e.n == 0) { e.key = key; e.n++; break; } }
    }
    dram_[addr] = v;
}

uint16_t DspCore::IncAr(int reg) {
    uint32_t ar = r_[reg], wr = r_[WR0 + reg];
    uint32_t nar = ar + 1;
    if ((nar ^ ar) > ((wr | 1) << 1)) nar -= wr + 1;
    return uint16_t(nar);
}
uint16_t DspCore::DecAr(int reg) {
    uint32_t ar = r_[reg], wr = r_[WR0 + reg];
    uint32_t nar = ar + wr;
    if (((nar ^ ar) & ((wr | 1) << 1)) > wr) nar -= wr + 1;
    return uint16_t(nar);
}
uint16_t DspCore::AddAr(int reg, int16_t ix) {
    uint32_t ar = r_[reg], wr = r_[WR0 + reg];
    uint32_t mx = (wr | 1) << 1;
    uint32_t nar = ar + uint32_t(int32_t(ix));
    uint32_t dar = (nar ^ ar ^ uint32_t(int32_t(ix))) & mx;
    if (ix >= 0) { if (dar > wr) nar -= wr + 1; }
    else { if ((((nar + wr + 1) ^ nar) & dar) <= wr) nar += wr + 1; }
    return uint16_t(nar);
}
uint16_t DspCore::SubAr(int reg, int16_t ix) {
    uint32_t ar = r_[reg], wr = r_[WR0 + reg];
    uint32_t mx = (wr | 1) << 1;
    uint32_t nar = ar - uint32_t(int32_t(ix));
    uint32_t dar = (nar ^ ar ^ ~uint32_t(int32_t(ix))) & mx;
    if (uint32_t(int32_t(ix)) > 0xFFFF8000u) { if (dar > wr) nar -= wr + 1; }
    else { if ((((nar + wr + 1) ^ nar) & dar) <= wr) nar += wr + 1; }
    return uint16_t(nar);
}

void DspCore::Flags64(int64_t v, bool carry, bool overflow) {
    uint16_t sr = r_[SR] & ~uint16_t(0x3F);
    if (carry) sr |= SR_C;
    if (overflow) sr |= SR_O | SR_OS;
    if (v == 0) sr |= SR_Z;
    if (v < 0) sr |= SR_S;
    if (v != int64_t(int32_t(v))) sr |= SR_S32;
    uint64_t top = uint64_t(v) & 0xC0000000u;
    if (top == 0 || top == 0xC0000000u) sr |= SR_TB;
    r_[SR] = sr;
}
void DspCore::Flags16(int16_t v, bool carry, bool overflow, bool aboveS32) {
    uint16_t sr = r_[SR] & ~uint16_t(0x3F);
    if (carry) sr |= SR_C;
    if (overflow) sr |= SR_O | SR_OS;
    if (v == 0) sr |= SR_Z;
    if (v < 0) sr |= SR_S;
    if (aboveS32) sr |= SR_S32;
    uint16_t top = uint16_t(v) & 0xC000u;
    if (top == 0 || top == 0xC000u) sr |= SR_TB;
    r_[SR] = sr;
}
bool DspCore::Cond(uint32_t cc) const {
    const uint16_t sr = r_[SR];
    const bool c = sr & SR_C, o = sr & SR_O, z = sr & SR_Z, s = sr & SR_S, s32 = sr & SR_S32, tb = sr & SR_TB, lz = sr & SR_LZ;
    switch (cc & 15u) {
    case 0x0: return s == o;
    case 0x1: return s != o;
    case 0x2: return s == o && !z;
    case 0x3: return s != o || z;
    case 0x4: return !z;
    case 0x5: return z;
    case 0x6: return !c;
    case 0x7: return c;
    case 0x8: return !s32;
    case 0x9: return s32;
    case 0xA: return (s32 || tb) && !z;
    case 0xB: return (!s32 && !tb) || z;
    case 0xC: return !lz;
    case 0xD: return lz;
    case 0xE: return o;
    default: return true;
    }
}

// ---------------------------------------------------------------- hardware registers

void DspCore::DoDma() {
    const uint16_t ctl = hw_[0xC9];
    uint32_t addr = (uint32_t(hw_[0xCE]) << 16) | hw_[0xCF];
    uint32_t dsp = hw_[0xCD];
    uint32_t len = hw_[0xCB];
    static uint32_t s_dmaCount = 0;
    const bool verbose = trace && (s_dmaCount++ < 400u);
    if (verbose) std::printf("[DSP] DMA ctl=%04x mem=%08x dsp=%04x len=%04x (c0=%04x) pc=%04x\n", ctl, addr, dsp, len, hw_[0xC0], pc_);
    uint8_t* p = mem ? mem(addr, len) : nullptr;
    if (trace && p && !(ctl & 1) && (len == 0x1b0u || len == 0xc0u)) { // voice block / command list: sample them
        static uint32_t s_seen[2] = {};
        uint32_t& n = s_seen[len == 0xc0u];
        if (n < 3u || (n % 2000u) == 0u) {
            std::printf("[DSP] %s @%08x:", len == 0xc0u ? "command list" : "voice block", addr);
            for (uint32_t i = 0; i + 1 < len; i += 2) std::printf(" %02x%02x", p[i], p[i + 1]);
            std::printf("\n");
        }
        n++;
        if (len == 0xc0u && p[6] == 0 && p[7] == 2 && (p[8] | p[9] | p[10] | p[11])) { // "process voices" with a real list
            static uint32_t s_v = 0;
            if (s_v < 4u || (s_v % 3000u) == 0u) {
                uint32_t va = (uint32_t(p[8]) << 24) | (uint32_t(p[9]) << 16) | (uint32_t(p[10]) << 8) | p[11];
                for (int k = 0; k < 3 && va; k++) {
                    const uint8_t* v = mem(va, 0x300);
                    if (!v) break;
                    std::printf("[DSP] voice @%08x:", va);
                    for (uint32_t i = 0; i < 0x300u; i += 2) std::printf(" %02x%02x", v[i], v[i + 1]);
                    std::printf("\n");
                    va = (uint32_t(v[0]) << 24) | (uint32_t(v[1]) << 16) | (uint32_t(v[2]) << 8) | v[3];
                }
            }
            s_v++;
        }
    }
    if (!p) { if (trace) std::printf("[DSP] DMA to unmapped memory %08x\n", addr); return; }
    if (trace && (ctl & 1) && !(ctl & 2) && len >= 0x600u) { // mix buffers going back to the CPU: how loud?
        static uint32_t n = 0, peak = 0;
        for (uint32_t i = 0; i + 1 < len; i += 2) {
            uint32_t a2 = (dsp + i / 2) & 0xFFFFu;
            int v = a2 < 0xFF00u ? int16_t(dram_[a2]) : 0;
            if (v < 0) v = -v;
            if (uint32_t(v) > peak) peak = uint32_t(v);
        }
        if (n == 990u) { probeOn_ = true; for (auto& e : probe_) e = {}; }
        if (n == 999u && probeOn_) {
            probeOn_ = false;
            std::printf("[DSP] non-zero data writes (pc:page count):");
            for (auto& e : probe_) if (e.n) std::printf(" %04x:%02x00 %u", e.key >> 8, e.key & 0xFF, e.n);
            std::printf("\n");
        }
        if (++n >= 1000u) { std::printf("[DSP] mix buffers returned to the CPU: peak word %u; sample reader peak %u\n", peak, accPeak_); n = 0; peak = 0; accPeak_ = 0; }
    }
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        uint32_t a = (dsp + i / 2) & 0xFFFFu;
        if (ctl & 1) { // DSP -> CPU
            uint16_t v = (ctl & 2) ? Code(uint16_t(a)) : (a < 0xFF00u ? dram_[a] : 0);
            p[i] = uint8_t(v >> 8);
            p[i + 1] = uint8_t(v);
        } else {
            uint16_t v = uint16_t((p[i] << 8) | p[i + 1]);
            if (ctl & 2) { if (a < iram_.size()) { iram_[a] = v; jitFlush_ = true; } }
            else if (a < 0xFF00u) dram_[a] = v;
        }
    }
}

uint16_t DspCore::AcceleratorRead() {
    uint32_t start = (uint32_t(hw_[0xD4]) << 16) | hw_[0xD5];
    uint32_t end   = (uint32_t(hw_[0xD6]) << 16) | hw_[0xD7];
    uint32_t cur   = (uint32_t(hw_[0xD8]) << 16) | hw_[0xD9];
    // FFBC holds bits 31..29 of the sample data's physical address (the address registers count nibbles,
    // words or bytes within that 512 MiB window).
    const uint32_t base = uint32_t(hw_[0xBC] & 7u) << 29;
    auto rd8 = [&](uint32_t a) -> uint8_t {
        uint8_t* p = mem ? mem(base | (a & 0x1FFFFFFFu), 1) : nullptr;
        if (!p && trace) { static uint32_t n = 0; if (n++ < 8u) std::printf("[DSP] sample read from unmapped %08x\n", base | a); }
        return p ? *p : 0;
    };
    if (trace) {
        static uint32_t n = 0;
        if ((n++ % 2000000u) == 0u) std::printf("[DSP] sample reader: format %04x top %x start %08x end %08x cur %08x gain %04x\n", hw_[0xD1], hw_[0xBC], start, end, cur, hw_[0xDE]);
    }
    int32_t val = 0;
    switch (hw_[0xD1]) {
    case 0x00: { // ADPCM, address in nibbles
        if ((cur & 15u) == 0) { hw_[0xDA] = rd8(cur >> 1); cur += 2; } // frame header: read on entering a frame
        int scale = 1 << (hw_[0xDA] & 0xF);
        uint32_t ci = (hw_[0xDA] >> 4) & 7u;
        int32_t c1 = int16_t(hw_[0xA0 + ci * 2]), c2 = int16_t(hw_[0xA1 + ci * 2]);
        int nib = (cur & 1) ? (rd8(cur >> 1) & 0xF) : (rd8(cur >> 1) >> 4);
        if (nib >= 8) nib -= 16;
        val = scale * nib + ((0x400 + c1 * int16_t(hw_[0xDB]) + c2 * int16_t(hw_[0xDC])) >> 11);
        if (val > 0x7FFF) val = 0x7FFF; else if (val < -0x8000) val = -0x8000;
        hw_[0xDC] = hw_[0xDB];
        hw_[0xDB] = uint16_t(val);
        cur++;
        break;
    }
    case 0x0A: // 16-bit PCM, address in words
        val = int16_t((rd8(cur * 2) << 8) | rd8(cur * 2 + 1));
        hw_[0xDC] = hw_[0xDB];
        hw_[0xDB] = uint16_t(val);
        cur++;
        break;
    case 0x19: // 8-bit PCM, address in bytes
        val = int8_t(rd8(cur)) << 8;
        hw_[0xDC] = hw_[0xDB];
        hw_[0xDB] = uint16_t(val);
        cur++;
        break;
    default:
        if (trace) std::printf("[DSP] accelerator format %04x not handled\n", hw_[0xD1]);
        cur++;
        break;
    }
    { uint32_t m = uint32_t(val < 0 ? -val : val); if (m > accPeak_) accPeak_ = m; }
    if (cur > end) {
        cur = start;
        pendingExc_ |= 1u << 5; // accelerator address overflow: the microcode handles looping
    }
    hw_[0xD8] = uint16_t(cur >> 16);
    hw_[0xD9] = uint16_t(cur);
    return uint16_t(val);
}

uint16_t DspCore::HwRead(uint16_t addr) {
    hwTouched_ = true;
    const uint32_t a = addr & 0xFFu;
    // A CPU mailbox access can race the decision to sleep. Recheck
    // after publishing the idle state so the wakeup cannot be lost.
    auto pollMail = [&](const std::atomic<uint32_t>& box, bool waitWhileFull) {
        auto waiting = [&] { return bool(box.load() & 0x80000000u) == waitWhileFull; };
        if (waiting() && ++idleSpins_ > 64) {
            idle_ = true;
            working_ = false;
            if (!waiting()) {
                working_ = true;
                idle_ = false;
            }
        }
        return uint16_t(box.load() >> 16);
    };
    switch (a) {
    case 0xFC: return pollMail(dmb_, true);
    case 0xFD: return uint16_t(dmb_);
    case 0xFE: return pollMail(cmb_, false);
    case 0xFF: {
        uint16_t v = uint16_t(cmb_);
        if ((cmb_ & 0x80000000u) && logBudget_ && logBudget_--) std::printf("[DSP] got mail %08x at pc=%04x\n", cmb_ & 0x7FFFFFFFu, pc_);
        cmb_ &= 0x7FFFFFFFu;
        idleSpins_ = 0;
        return v;
    }
    case 0xC9: return hw_[a] & ~uint16_t(4); // DMA never busy
    case 0xDD: return AcceleratorRead();
    default:
        if (trace && !(a >= 0xA0 && a < 0xB0) && !(a >= 0xC9 && a <= 0xDF)) {
            static uint32_t seen[8] = {};
            if (!(seen[a >> 5] & (1u << (a & 31)))) { seen[a >> 5] |= 1u << (a & 31); std::printf("[DSP] read of register %04x (=%04x) at pc=%04x\n", addr, hw_[a], pc_); }
        }
        return hw_[a];
    }
}

void DspCore::HwWrite(uint16_t addr, uint16_t v) {
    hwTouched_ = true;
    const uint32_t a = addr & 0xFFu;
    idleSpins_ = 0;
    switch (a) {
    case 0xFB:
        if (v & 1) { if (logBudget_ && logBudget_--) std::printf("[DSP] interrupt to CPU at pc=%04x\n", pc_); irqSteps.store(stepsRun.load(std::memory_order_relaxed), std::memory_order_relaxed); cpuIrq_.store(true, std::memory_order_release); }
        return;
    case 0xFC: dmb_ = (dmb_ & 0x0000FFFFu) | (uint32_t(v & 0x7FFFu) << 16); return;
    case 0xFD:
        dmb_ = (dmb_ & 0x7FFF0000u) | v | 0x80000000u;
        if (logBudget_ && logBudget_--) std::printf("[DSP] mail to CPU %08x at pc=%04x\n", dmb_ & 0x7FFFFFFFu, pc_);
        return;
    case 0xCB:
        hw_[a] = v;
        DoDma();
        return;
    default:
        if (a == 0xD0 || a == 0xFA || a == 0xEE || a == 0xC8) AudEvent("dsp writes TV stream register", a, v);
        {   // audio.format: a register outside the per-period ones takes a new value
            static const bool s_format = debug::Value("audio.format") != nullptr;
            const bool periodic = (a >= 0xA0 && a < 0xB0) || (a >= 0xC9 && a <= 0xDF) || a == 0xBE || a == 0xBF || a == 0xCA || a == 0xFA || a == 0xEE || a == 0xBC;
            if (s_format && !periodic && hw_[a] != v) std::printf("[DSP] register %04x: %04x -> %04x at pc=%04x\n", addr, hw_[a], v, pc_);
        }
        if (trace && !(a >= 0xA0 && a < 0xB0) && !(a >= 0xC9 && a <= 0xDF)) {
            static uint32_t n = 0;
            if (n++ < 200) std::printf("[DSP] write of register %04x = %04x at pc=%04x\n", addr, v, pc_);
        }
        hw_[a] = v;
        if (a == 0xBDu && !(v & 0x8000u)) aout_[0].remain = 0;
        if (a == 0xC8u && !(v & 0x8000u)) aout_[1].remain = 0;
        return;
    }
}

// Audio output. Registers (worked out from the Wii U output program):
//   the TV's output (channel 1 here): address low FFD0, high FFFA (13 bits) + FFEE (top 3 bits), length FFC8 =
//       0x8000 | bytes/32
//   the GamePad's (channel 0 here): address low FFBF, high FFBE + FFCA, length FFBD
// Which is which: with the console set to six-channel sound, the sound library that mixes on the DSP gives the
// FFC8 output blocks of 180 x 32 bytes in buffers 5760 bytes apart and the FFBD output blocks of 60 x 32 in
// buffers 1920 apart: 480 frames each, of six channels and of two. Only the TV's output carries six.
// The address is latched when a block starts; when the block has been played the DSP takes exception 6
// and programs the address of the block after next. ASSUMPTION: the exception comes with the TV's output, and
// with the GamePad's only while the TV's is stopped.
void DspCore::AudioAdvance(uint32_t frames) {
    Guard g(*this);
    static const uint8_t kLo[2] = { 0xBF, 0xD0 }, kHi[2] = { 0xBE, 0xFA }, kTop[2] = { 0xCA, 0xEE }, kLen[2] = { 0xBD, 0xC8 };
    const bool tvOn = (hw_[kLen[1]] & 0x8000u) != 0;
    for (int ch = 0; ch < 2; ch++) {
        AudioOut& o = aout_[ch];
        const uint16_t len = hw_[kLen[ch]];
        if (!(len & 0x8000u)) { o.remain = 0; continue; }
        uint32_t left = frames * frameBytes[ch];
        for (int pass = 0; pass < 4 && left; pass++) {
            if (o.remain == 0) {
                o.addr = (((uint32_t(hw_[kTop[ch]]) << 13) | (hw_[kHi[ch]] & 0x1FFFu)) << 16) | hw_[kLo[ch]];
                o.remain = uint32_t(len & 0x7FFFu) * 32u;
                if (o.remain == 0) break;
            }
            const uint32_t n = left < o.remain ? left : o.remain;
            if (ch == 1 && n == 576u && mem) { // diagnostics: what changed in this block while it was "playing"
                static const bool s_stats = debug::Value("audio.stats") != nullptr;
                static uint8_t atStart[576]; static bool have = false; static uint32_t haveAddr = 0;
                static uint32_t blocks = 0, changed = 0, firstSum = 0, lastSum = 0, addrLog[8], nAddr = 0;
                if (s_stats) {
                    if (const uint8_t* now = mem(o.addr, n)) {
                        if (have && haveAddr == o.addr) {
                            int first = -1, last = -1;
                            for (int i = 0; i < 576; i++) if (now[i] != atStart[i]) { if (first < 0) first = i; last = i; }
                            if (first >= 0) { changed++; firstSum += uint32_t(first / 4); lastSum += uint32_t(last / 4); }
                        }
                        if (nAddr < 8) addrLog[nAddr++] = o.addr;
                        if (++blocks >= 1000u) {
                            std::printf("[AUDIO] TV blocks rewritten while playing: %u of 1000 (frames %u..%u on average); addresses:", changed, changed ? firstSum / changed : 0, changed ? lastSum / changed : 0);
                            for (uint32_t i = 0; i < nAddr; i++) std::printf(" %08x", addrLog[i]);
                            std::printf("\n");
                            blocks = changed = firstSum = lastSum = nAddr = 0;
                        }
                    }
                    // snapshot of the block that starts now (the one latched for the next period)
                    const uint32_t next = (((uint32_t(hw_[kTop[ch]]) << 13) | (hw_[kHi[ch]] & 0x1FFFu)) << 16) | hw_[kLo[ch]];
                    if (const uint8_t* nx = mem(next, 576)) { std::memcpy(atStart, nx, 576); have = true; haveAddr = next; } else have = false;
                }
            }
            if (audioOut) audioOut(ch, o.addr, n);
            o.addr += n;
            o.remain -= n;
            left -= n;
            if (o.remain == 0) {
                // The next block's address is taken now, at the instant the interrupt is raised: what the
                // handler programs in response applies to the block after that.
                o.addr = (((uint32_t(hw_[kTop[ch]]) << 13) | (hw_[kHi[ch]] & 0x1FFFu)) << 16) | hw_[kLo[ch]];
                o.remain = uint32_t(len & 0x7FFFu) * 32u;
                if (running_ && (ch == 1 || !tvOn)) { pendingExc_ |= 1u << 6; working_ = true; idle_ = false; }
                if (ch == 1) {
                    static const bool s_stats = debug::Value("audio.stats") != nullptr;
                    static uint32_t count = 0;
                    count++;
                    if (s_stats && count == 14000u) g_audArmed = 1;
                    if (count == 14040u) g_audArmed = 0;
                    AudEvent("TV block done; next block latched at", o.addr, o.remain);
                }
                if (audioBlockDone) audioBlockDone(ch);
            }
        }
    }
}

// ---------------------------------------------------------------- extended opcodes

void DspCore::Ext(uint16_t ext) {
    auto log = [&](uint32_t reg, uint16_t v) { if (extN_ < 4) extLog_[extN_++] = { uint8_t(reg), v }; };
    auto logLoad = [&](uint32_t reg, uint16_t v) {
        log(reg, v);
        if ((reg == ACM0 || reg == ACM1) && (r_[SR] & SR_SXM)) {
            // handled when applying: the accumulator is sign-extended and its low word cleared
        }
    };
    if (ext >= 0xC0) {
        const uint32_t s = ext & 3u;
        if (s == 3) { // LDAX $axR, @$arS
            const uint32_t sreg = (ext >> 5) & 1u, rreg = (ext >> 4) & 1u;
            log(AXH0 + rreg, DRead(r_[sreg]));
            log(AXL0 + rreg, DRead(r_[3]));
            uint16_t na = (ext & 4) ? AddAr(int(sreg), int16_t(r_[IX0 + sreg])) : IncAr(int(sreg));
            uint16_t n3 = (ext & 8) ? AddAr(3, int16_t(r_[IX0 + 3])) : IncAr(3);
            r_[sreg] = na;
            r_[3] = n3;
        } else { // LD $ax0.D, $ax1.R, @$arS
            const uint32_t dreg = (ext >> 5) & 1u, rreg = (ext >> 4) & 1u;
            log(AXL0 + dreg * 2u, DRead(r_[s]));
            log(AXL1 + rreg * 2u, DRead(r_[3]));
            uint16_t na = (ext & 4) ? AddAr(int(s), int16_t(r_[IX0 + s])) : IncAr(int(s));
            uint16_t n3 = (ext & 8) ? AddAr(3, int16_t(r_[IX0 + 3])) : IncAr(3);
            r_[s] = na;
            r_[3] = n3;
        }
    } else if (ext >= 0x80) {
        const uint32_t dreg = AXL0 + ((ext >> 4) & 3u), acm = ACM0 + (ext & 1u);
        if (ext & 2) { // SL: store to @ar0, load from @ar3
            DWrite(r_[0], ReadRegSat(acm));
            log(dreg, DRead(r_[3]));
        } else {       // LS: load from @ar0, store to @ar3
            DWrite(r_[3], ReadRegSat(acm));
            log(dreg, DRead(r_[0]));
        }
        uint16_t n0 = (ext & 4) ? AddAr(0, int16_t(r_[IX0])) : IncAr(0);
        uint16_t n3 = (ext & 8) ? AddAr(3, int16_t(r_[IX0 + 3])) : IncAr(3);
        r_[0] = n0;
        r_[3] = n3;
    } else if (ext >= 0x40) { // L / LN
        const uint32_t dreg = AXL0 + ((ext >> 3) & 7u), s = ext & 3u;
        logLoad(dreg, DRead(r_[s]));
        r_[s] = (ext & 4) ? AddAr(int(s), int16_t(r_[IX0 + s])) : IncAr(int(s));
    } else if (ext >= 0x20) { // S / SN
        const uint32_t sreg = ACL0 + ((ext >> 3) & 3u), d = ext & 3u;
        DWrite(r_[d], ReadRegSat(sreg));
        r_[d] = (ext & 4) ? AddAr(int(d), int16_t(r_[IX0 + d])) : IncAr(int(d));
    } else if (ext >= 0x10) { // MV
        log(AXL0 + ((ext >> 2) & 3u), ReadRegSat(ACL0 + (ext & 3u)));
    } else {
        const uint32_t reg = ext & 3u;
        switch (ext >> 2) {
        case 1: r_[reg] = DecAr(int(reg)); break;
        case 2: r_[reg] = IncAr(int(reg)); break;
        case 3: r_[reg] = AddAr(int(reg), int16_t(r_[IX0 + reg])); break;
        default: break;
        }
    }
}

void DspCore::ExtApply() {
    for (int i = 0; i < extN_; i++) {
        r_[extLog_[i].reg] = extLog_[i].val;
        ExtendAcc(extLog_[i].reg);
    }
    extN_ = 0;
}

// ---------------------------------------------------------------- execution

void DspCore::HandleLoop() {
    const uint16_t loopAddr = stack_[2][sp_[2]];
    uint16_t& counter = stack_[3][sp_[3]];
    if (loopAddr > 0 && counter > 0 && uint16_t(pc_ - 1) == loopAddr) {
        counter--;
        if (counter > 0) pc_ = stack_[0][sp_[0]];
        else { Pop(0); Pop(2); Pop(3); }
    }
}

void DspCore::CheckExceptions() {
    for (uint32_t i = 1; i < 8; i++) {
        if (!(pendingExc_ & (1u << i))) continue;
        const bool enabled = (i == 7) ? (r_[SR] & SR_EIE) != 0 : (i == 6) ? (r_[SR] & 0x1400u) != 0 : (r_[SR] & SR_IE) != 0;
        if (!enabled) continue;
        Push(0, pc_);
        Push(1, r_[SR]);
        pc_ = uint16_t(i * 2);
        pendingExc_ &= ~(1u << i);
        // Taking an exception masks its class until RTI restores SR, so a handler is never re-entered.
        if (i == 7) r_[SR] &= ~uint16_t(SR_EIE); else if (i == 6) r_[SR] &= ~uint16_t(0x1400u); else r_[SR] &= ~uint16_t(SR_IE);
        idle_ = false;
        break;
    }
}

static uint32_t InsnSize(uint16_t op) {
    if ((op & 0xFFE0u) == 0x0080u || (op & 0xFFE0u) == 0x00C0u || (op & 0xFFE0u) == 0x00E0u) return 2; // LRI LR SR
    if ((op & 0xFFE0u) == 0x0060u) return 2;                              // BLOOP
    if ((op & 0xFF00u) == 0x1100u || (op & 0xFF00u) == 0x1600u) return 2; // BLOOPI SI
    if ((op & 0xFE00u) == 0x0200u) {
        uint32_t sub = op & 0x00F0u;
        if (sub == 0x10u || sub == 0x70u || sub == 0xD0u || sub == 0xF0u) return 1; // ILRR, IFcc, RETcc, RTIcc
        if ((op & 0xFEFFu) == 0x02CAu || (op & 0xFEFFu) == 0x02CBu) return 1;       // LSRN ASRN
        return 2;
    }
    return 1;
}

void DspCore::Step() {
    const uint16_t op = Fetch();
    const uint32_t hi = op >> 12;
    instructions++;
    static const bool s_profile = debug::Value("dsp.profile") != nullptr;
    if (s_profile) { // which instructions carry the load (printed every 400M instructions)
        static std::vector<uint32_t> hist(65536, 0), pcs(65536, 0);
        hist[op]++; pcs[uint16_t(pc_ - 1)]++;
        if (instructions % 400000000ull == 0) {
            std::vector<uint32_t> idx(65536);
            for (uint32_t i = 0; i < 65536; i++) idx[i] = i;
            std::partial_sort(idx.begin(), idx.begin() + 60, idx.end(), [&](uint32_t x, uint32_t y) { return hist[x] > hist[y]; });
            std::printf("[DSPPROF] top opcodes:");
            for (int i = 0; i < 60; i++) { uint32_t sz; uint16_t code[2] = { uint16_t(idx[i]), 0 }; std::printf("\n  %5.2f%% %04x %s", hist[idx[i]] / 4000000.0, idx[i], Disassemble(code, 0, sz).c_str()); }
            uint32_t fam[16] = {}; for (uint32_t i = 0; i < 65536; i++) fam[i >> 12] += hist[i];
            std::printf("\n[DSPPROF] by top nibble:"); for (int i = 0; i < 16; i++) std::printf(" %x:%.1f%%", i, fam[i] / 4000000.0);
            for (uint32_t i = 0; i < 65536; i++) idx[i] = i;
            std::partial_sort(idx.begin(), idx.begin() + 40, idx.end(), [&](uint32_t x, uint32_t y) { return pcs[x] > pcs[y]; });
            std::printf("\n[DSPPROF] top pcs:"); for (int i = 0; i < 40; i++) std::printf(" %04x:%.1f%%", idx[i], pcs[idx[i]] / 4000000.0);
            std::printf("\n"); std::fflush(stdout);
            std::fill(hist.begin(), hist.end(), 0); std::fill(pcs.begin(), pcs.end(), 0);
        }
    }
    if (hi >= 3) {
        const uint32_t d = (op >> 8) & 1u;
        Ext(hi == 3 ? (op & 0x7Fu) : (op & 0xFFu));
        auto addTo = [&](int64_t b) { int64_t a = Acc(int(d)); int64_t res = a + b; SetAcc(int(d), res); res = Acc(int(d)); Flags64(res, uint64_t(a) > uint64_t(res), (((a ^ res) & (b ^ res)) >> 39) & 1); };
        auto subFrom = [&](int64_t b) { int64_t a = Acc(int(d)); int64_t res = a - b; SetAcc(int(d), res); res = Acc(int(d)); Flags64(res, uint64_t(a) >= uint64_t(res), (((a ^ res) & (-b ^ res)) >> 39) & 1); };
        auto logic = [&](uint16_t v) { r_[ACM0 + d] = v; Flags16(int16_t(v), false, false, Acc(int(d)) != int64_t(int32_t(Acc(int(d))))); };
        auto shiftBy = [&](uint16_t amount, bool arith) {
            int shift = ((amount & 0x3F) == 0) ? 0 : (amount & 0x40) ? int(amount & 0x3F) - 0x40 : int(amount & 0x3F);
            int64_t a = Acc(int(d));
            if (shift > 0) a = int64_t(uint64_t(a) << shift);
            else if (shift < 0) a = arith ? (a >> -shift) : int64_t((uint64_t(a) & 0xFFFFFFFFFFull) >> -shift);
            SetAcc(int(d), a);
            Flags64(Acc(int(d)));
        };
        switch (hi) {
        case 0x3:
            if (!(op & 0x80u)) {
                const uint32_t s = (op >> 9) & 1u;
                switch ((op >> 10) & 3u) {
                case 0: logic(r_[ACM0 + d] ^ r_[AXH0 + s]); break;
                case 1: logic(r_[ACM0 + d] & r_[AXH0 + s]); break;
                case 2: logic(r_[ACM0 + d] | r_[AXH0 + s]); break;
                default: if (op & 0x200u) logic(r_[ACM0 + d] | r_[ACM0 + (1 - d)]); else logic(r_[ACM0 + d] & r_[ACM0 + (1 - d)]); break;
                }
            } else {
                switch ((op >> 9) & 7u) {
                case 0: logic(r_[ACM0 + d] ^ r_[ACM0 + (1 - d)]); break;      // XORC
                case 1: logic(uint16_t(~r_[ACM0 + d])); break;                // NOT
                case 2: case 3: shiftBy(r_[AXH0 + ((op >> 9) & 1u)], false); break; // LSRNRX
                case 4: case 5: shiftBy(r_[AXH0 + ((op >> 9) & 1u)], true); break;  // ASRNRX
                case 6: shiftBy(r_[ACM0 + (1 - d)], false); break;            // LSRNR
                default: shiftBy(r_[ACM0 + (1 - d)], true); break;            // ASRNR
                }
            }
            break;
        case 0x4: case 0x5: {
            int64_t b;
            const uint32_t sel = (op >> 9) & 7u;
            if (sel < 4) b = int64_t(int16_t(r_[AXL0 + sel])) << 16;
            else if (sel < 6) b = Ax(int(sel - 4));
            else if (sel == 6) b = Acc(int(1 - d));
            else b = Prod();
            if (hi == 4) addTo(b); else subFrom(b);
            break;
        }
        case 0x6: {
            int64_t b;
            const uint32_t sel = (op >> 9) & 7u;
            if (sel < 4) b = int64_t(int16_t(r_[AXL0 + sel])) << 16;
            else if (sel < 6) b = Ax(int(sel - 4));
            else if (sel == 6) b = Acc(int(1 - d));
            else b = Prod();
            SetAcc(int(d), b);
            Flags64(Acc(int(d)));
            break;
        }
        case 0x7:
            switch ((op >> 9) & 7u) {
            case 0: case 1: addTo(int64_t(r_[AXL0 + ((op >> 9) & 1u)])); break; // ADDAXL
            case 2: addTo(0x10000); break;  // INCM
            case 3: addTo(1); break;        // INC
            case 4: subFrom(0x10000); break;// DECM
            case 5: subFrom(1); break;      // DEC
            case 6: { int64_t a = -Acc(int(d)); SetAcc(int(d), a); Flags64(Acc(int(d))); break; } // NEG
            default: { int64_t a = -Prod(); SetAcc(int(d), a); Flags64(Acc(int(d))); break; }      // MOVNP
            }
            break;
        case 0x8: {
            const uint32_t sub = (op >> 8) & 15u;
            switch (sub) {
            case 0x0: case 0x8: break; // NX
            case 0x1: case 0x9: SetAcc(int((op >> 11) & 1u), 0); Flags64(0); break; // CLR
            case 0x2: { int64_t a = Acc(0), b = Acc(1), res = Sext40(a - b); Flags64(res, uint64_t(a) >= uint64_t(res), (((a ^ res) & (-b ^ res)) >> 39) & 1); break; } // CMP
            case 0x4: SetProd(0); break; // CLRP (the hardware leaves a pattern; the value is zero)
            case 0x5: Flags64(Prod()); break;
            case 0x6: case 0x7: Flags16(int16_t(r_[AXH0 + (sub & 1u)]), false, false, false); break; // TSTAXH
            case 0xA: r_[SR] &= ~uint16_t(SR_AM); break;  // M2
            case 0xB: r_[SR] |= SR_AM; break;             // M0
            case 0xC: r_[SR] &= ~uint16_t(SR_SU); break;  // CLR15
            case 0xD: r_[SR] |= SR_SU; break;             // SET15
            case 0xE: r_[SR] &= ~uint16_t(SR_SXM); break; // SET16
            case 0xF: r_[SR] |= SR_SXM; break;            // SET40
            default: break;
            }
            break;
        }
        case 0x9: case 0xA: case 0xC: case 0xD: {
            // MUL / MULX / MULC families and the single-register operations sharing their rows.
            const uint32_t low = (op >> 8) & 7u;
            const uint32_t sbit = (op >> 11) & 1u;
            if (low == 1) {
                if (hi == 0x9) { int r = int(sbit); SetAcc(r, Acc(r) >> 16); Flags64(Acc(r)); }                // ASR16
                else if (hi == 0xA) { int r = int(sbit); int64_t a = Acc(r); if (a < 0) a = -a; SetAcc(r, a); Flags64(Acc(r)); } // ABS
                else { // CMPAR $acS, $axR.h   (110r s001)
                    int s = int((op >> 11) & 1u), rr = int((op >> 12) & 1u);
                    int64_t a = Acc(s), b = int64_t(int16_t(r_[AXH0 + rr])) << 16, res = Sext40(a - b);
                    Flags64(res, uint64_t(a) >= uint64_t(res), (((a ^ res) & (-b ^ res)) >> 39) & 1);
                }
                break;
            }
            int64_t prod;
            if (hi == 0x9) prod = Mul(r_[AXL0 + sbit], r_[AXH0 + sbit], 0);
            else if (hi == 0xA || hi == 0xB) {
                const uint32_t s = (op >> 12) & 1u, t = (op >> 11) & 1u;
                uint16_t a = s ? r_[AXH0] : r_[AXL0], b = t ? r_[AXH1] : r_[AXL1];
                if (!s && !t) prod = Mul(a, b, 1);
                else if (!s && t) prod = Mul(a, b, 2);
                else if (s && !t) prod = Mul(b, a, 2);
                else prod = Mul(a, b, 0);
            } else {
                const uint32_t s = (op >> 12) & 1u, t = (op >> 11) & 1u;
                prod = Mul(r_[ACM0 + s], r_[AXH0 + t], 0);
            }
            const int r = int(d);
            switch (low >> 1) {
            case 1: { int64_t a = ProdRound(); SetProd(prod); SetAcc(r, a); Flags64(Acc(r)); break; }           // ..MVZ
            case 2: { int64_t a = Acc(r) + Prod(); SetProd(prod); SetAcc(r, a); Flags64(Acc(r)); break; }       // ..AC
            case 3: { int64_t a = Prod(); SetProd(prod); SetAcc(r, a); Flags64(Acc(r)); break; }                // ..MV
            default: SetProd(prod); break;
            }
            break;
        }
        case 0xB:
            if (((op >> 8) & 7u) == 1) { int r = int((op >> 11) & 1u); Flags64(Acc(r)); }                       // TST
            else {
                // MULX family lives at 0xA000-0xBFFF (101s t...)
                const uint32_t s = (op >> 12) & 1u, t = (op >> 11) & 1u, low = (op >> 8) & 7u;
                uint16_t a = s ? r_[AXH0] : r_[AXL0], b = t ? r_[AXH1] : r_[AXL1];
                int64_t prod = (!s && !t) ? Mul(a, b, 1) : (!s && t) ? Mul(a, b, 2) : (s && !t) ? Mul(b, a, 2) : Mul(a, b, 0);
                const int r = int(d);
                switch (low >> 1) {
                case 1: { int64_t v = ProdRound(); SetProd(prod); SetAcc(r, v); Flags64(Acc(r)); break; }
                case 2: { int64_t v = Acc(r) + Prod(); SetProd(prod); SetAcc(r, v); Flags64(Acc(r)); break; }
                case 3: { int64_t v = Prod(); SetProd(prod); SetAcc(r, v); Flags64(Acc(r)); break; }
                default: SetProd(prod); break;
                }
            }
            break;
        case 0xE: {
            const uint32_t s = (op >> 9) & 1u, t = (op >> 8) & 1u;
            int64_t p;
            if (op & 0x0800u) p = Mul(r_[ACM0 + s], r_[AXH0 + t], 0);                       // MADDC / MSUBC
            else p = Mul(s ? r_[AXH0] : r_[AXL0], t ? r_[AXH1] : r_[AXL1], 0);              // MADDX / MSUBX
            SetProd((op & 0x0400u) ? Prod() - p : Prod() + p);
            break;
        }
        default: // 0xF
            switch ((op >> 9) & 7u) {
            case 0: SetAcc(int(d), int64_t(uint64_t(Acc(int(d))) << 16)); Flags64(Acc(int(d))); break;                 // LSL16
            case 1: SetProd(Prod() + Mul(r_[AXL0 + d], r_[AXH0 + d], 0)); break;                                         // MADD
            case 2: SetAcc(int(d), int64_t((uint64_t(Acc(int(d))) & 0xFFFFFFFFFFull) >> 16)); Flags64(Acc(int(d))); break; // LSR16
            case 3: SetProd(Prod() - Mul(r_[AXL0 + d], r_[AXH0 + d], 0)); break;                                         // MSUB
            case 4: case 5: { // ADDPAXZ $acD, $axS
                int64_t oldProd = ProdRound();
                int64_t ax = Ax(int((op >> 9) & 1u)) & ~int64_t(0xFFFF);
                SetAcc(int(d), oldProd + ax);
                int64_t res = Acc(int(d));
                Flags64(res, uint64_t(oldProd) > uint64_t(res), false);
                break;
            }
            case 6: { // CLRL
                int64_t a = Acc(int(d));
                if (a & 0x10000) a = (a + 0x8000) & ~int64_t(0xFFFF); else a = (a + 0x7FFF) & ~int64_t(0xFFFF);
                SetAcc(int(d), a);
                Flags64(Acc(int(d)));
                break;
            }
            default: SetAcc(int(d), ProdRound()); Flags64(Acc(int(d))); break; // MOVPZ
            }
            break;
        }
        ExtApply();
        HandleLoop();
        return;
    }

    if (hi == 2) { // LRS / SRS
        const uint32_t reg = AXL0 + ((op >> 8) & 7u);
        const uint16_t addr = uint16_t((r_[CR] << 8) | (op & 0xFFu));
        if (op & 0x0800u) DWrite(addr, ReadRegSat(reg));
        else { WriteReg(reg, DRead(addr)); ExtendAcc(reg); }
        HandleLoop();
        return;
    }
    if (hi == 1) {
        switch ((op >> 8) & 15u) {
        case 0x0: { // LOOPI
            const uint16_t cnt = op & 0xFFu, loopPc = pc_;
            if (cnt) { Push(3, cnt); Push(2, loopPc); Push(0, pc_); }
            else pc_ = uint16_t(pc_ + InsnSize(Code(pc_)));
            return;
        }
        case 0x1: { // BLOOPI
            const uint16_t cnt = op & 0xFFu, end = Fetch();
            if (cnt) { Push(3, cnt); Push(2, end); Push(0, pc_); }
            else pc_ = uint16_t(end + InsnSize(Code(end)));
            return;
        }
        case 0x2: r_[SR] &= ~uint16_t(1u << (6 + (op & 7u))); break; // SBCLR
        case 0x3: r_[SR] |= uint16_t(1u << (6 + (op & 7u))); break;  // SBSET
        case 0x4: case 0x5: { // LSL / LSR / ASL / ASR immediate
            const int r = int((op >> 8) & 1u);
            const uint32_t kind = (op >> 6) & 3u, imm = op & 0x3Fu;
            int64_t a = Acc(r);
            if (kind == 0 || kind == 2) a = int64_t(uint64_t(a) << imm);
            else {
                const uint32_t sh = imm ? 0x40u - imm : 0u;
                a = (kind == 1) ? int64_t((uint64_t(a) & 0xFFFFFFFFFFull) >> sh) : (a >> sh);
            }
            SetAcc(r, a);
            Flags64(Acc(r));
            break;
        }
        case 0x6: { // SI @M, #I
            const uint16_t addr = uint16_t(int16_t(int8_t(op & 0xFFu)));
            DWrite(addr, Fetch());
            break;
        }
        case 0x7: { // JMPR / CALLR
            const uint32_t reg = (op >> 5) & 7u;
            if (Cond(op & 15u)) {
                const uint16_t target = r_[reg];
                if (op & 0x10u) Push(0, pc_);
                pc_ = target;
            }
            break;
        }
        case 0x8: case 0x9: { // LRR / LRRD / LRRI / LRRN
            const uint32_t s = (op >> 5) & 3u, dreg = op & 31u, mode = (op >> 7) & 3u;
            WriteReg(dreg, DRead(r_[s]));
            ExtendAcc(dreg);
            if (mode == 1) r_[s] = DecAr(int(s));
            else if (mode == 2) r_[s] = IncAr(int(s));
            else if (mode == 3) r_[s] = AddAr(int(s), int16_t(r_[IX0 + s]));
            break;
        }
        case 0xA: case 0xB: { // SRR / SRRD / SRRI / SRRN
            const uint32_t dreg = (op >> 5) & 3u, s = op & 31u, mode = (op >> 7) & 3u;
            DWrite(r_[dreg], ReadRegSat(s));
            if (mode == 1) r_[dreg] = DecAr(int(dreg));
            else if (mode == 2) r_[dreg] = IncAr(int(dreg));
            else if (mode == 3) r_[dreg] = AddAr(int(dreg), int16_t(r_[IX0 + dreg]));
            break;
        }
        default: { // MRR $D, $S
            const uint32_t dreg = (op >> 5) & 31u, s = op & 31u;
            WriteReg(dreg, ReadRegSat(s));
            ExtendAcc(dreg);
            break;
        }
        }
        HandleLoop();
        return;
    }

    // hi == 0
    if (op < 0x0200u) {
        if ((op & 0xFFE0u) == 0x0080u) { const uint32_t reg = op & 31u; WriteReg(reg, Fetch()); ExtendAcc(reg); }      // LRI
        else if ((op & 0xFFE0u) == 0x00C0u) { const uint32_t reg = op & 31u; WriteReg(reg, DRead(Fetch())); ExtendAcc(reg); } // LR
        else if ((op & 0xFFE0u) == 0x00E0u) { const uint32_t reg = op & 31u; DWrite(Fetch(), ReadRegSat(reg)); }       // SR
        else if ((op & 0xFFE0u) == 0x0040u) { // LOOP $R
            const uint16_t cnt = r_[op & 31u], loopPc = pc_;
            if (cnt) { Push(3, cnt); Push(2, loopPc); Push(0, pc_); }
            else pc_ = uint16_t(pc_ + InsnSize(Code(pc_)));
            return;
        } else if ((op & 0xFFE0u) == 0x0060u) { // BLOOP $R, addr
            const uint16_t cnt = r_[op & 31u], end = Fetch();
            if (cnt) { Push(3, cnt); Push(2, end); Push(0, pc_); }
            else pc_ = uint16_t(end + InsnSize(Code(end)));
            return;
        } else if ((op & 0xFFFCu) == 0x0004u) r_[op & 3u] = DecAr(int(op & 3u));
        else if ((op & 0xFFFCu) == 0x0008u) r_[op & 3u] = IncAr(int(op & 3u));
        else if ((op & 0xFFFCu) == 0x000Cu) r_[op & 3u] = SubAr(int(op & 3u), int16_t(r_[IX0 + (op & 3u)]));
        else if ((op & 0xFFF0u) == 0x0010u) r_[op & 3u] = AddAr(int(op & 3u), int16_t(r_[IX0 + ((op >> 2) & 3u)]));
        else if (op == 0x0021u) { running_ = false; if (trace) std::printf("[DSP] HALT at %04x\n", pc_ - 1); }
        HandleLoop();
        return;
    }
    if (op < 0x0400u) {
        const int r = int((op >> 8) & 1u);
        const uint32_t sub = (op >> 4) & 15u;
        switch (sub) {
        case 0x0: { int64_t a = Acc(r), b = int64_t(int16_t(Fetch())) << 16, res = a + b; SetAcc(r, res); res = Acc(r); Flags64(res, uint64_t(a) > uint64_t(res), (((a ^ res) & (b ^ res)) >> 39) & 1); break; } // ADDI
        case 0x1: { // ILRR family
            const uint32_t s = op & 3u, mode = (op >> 2) & 3u;
            r_[ACM0 + r] = Code(r_[s]);
            ExtendAcc(uint32_t(ACM0 + r));
            if (mode == 1) r_[s] = DecAr(int(s));
            else if (mode == 2) r_[s] = IncAr(int(s));
            else if (mode == 3) r_[s] = AddAr(int(s), int16_t(r_[IX0 + s]));
            break;
        }
        case 0x2: { uint16_t v = r_[ACM0 + r] ^ Fetch(); r_[ACM0 + r] = v; Flags16(int16_t(v), false, false, Acc(r) != int64_t(int32_t(Acc(r)))); break; }
        case 0x4: { uint16_t v = r_[ACM0 + r] & Fetch(); r_[ACM0 + r] = v; Flags16(int16_t(v), false, false, Acc(r) != int64_t(int32_t(Acc(r)))); break; }
        case 0x6: { uint16_t v = r_[ACM0 + r] | Fetch(); r_[ACM0 + r] = v; Flags16(int16_t(v), false, false, Acc(r) != int64_t(int32_t(Acc(r)))); break; }
        case 0x7: if (!Cond(op & 15u)) pc_ = uint16_t(pc_ + InsnSize(Code(pc_))); break; // IFcc
        case 0x8: { int64_t a = Acc(r), b = int64_t(int16_t(Fetch())) << 16, res = Sext40(a - b); Flags64(res, uint64_t(a) >= uint64_t(res), (((a ^ res) & (-b ^ res)) >> 39) & 1); break; } // CMPI
        case 0x9: { const uint16_t target = Fetch(); if (Cond(op & 15u)) { if (target >= 0x8000u) { RomEntry(target); return; } pc_ = target; } break; } // Jcc
        case 0xA: { const uint16_t imm = Fetch(); if ((r_[ACM0 + r] & imm) == 0) r_[SR] |= SR_LZ; else r_[SR] &= ~uint16_t(SR_LZ); break; }   // ANDF
        case 0xB: { const uint16_t target = Fetch(); if (Cond(op & 15u)) { if (target >= 0x8000u) { RomEntry(target); return; } Push(0, pc_); pc_ = target; } break; } // CALLcc
        case 0xC:
            if ((op & 0x000Fu) == 0x000Au || (op & 0x000Fu) == 0x000Bu) { // LSRN / ASRN: $ac0 by $ac1.m
                const uint16_t amount = r_[ACM1];
                int shift = ((amount & 0x3F) == 0) ? 0 : (amount & 0x40) ? int(amount & 0x3F) - 0x40 : int(amount & 0x3F);
                int64_t a = Acc(0);
                const bool arith = (op & 1u) != 0;
                if (shift > 0) a = arith ? (a >> shift) : int64_t((uint64_t(a) & 0xFFFFFFFFFFull) >> shift);
                else if (shift < 0) a = int64_t(uint64_t(a) << -shift);
                SetAcc(0, a);
                Flags64(Acc(0));
            } else { const uint16_t imm = Fetch(); if ((r_[ACM0 + r] & imm) == imm) r_[SR] |= SR_LZ; else r_[SR] &= ~uint16_t(SR_LZ); } // ANDCF
            break;
        case 0xD: if (Cond(op & 15u)) pc_ = Pop(0); break; // RETcc
        case 0xF: if (Cond(op & 15u)) { r_[SR] = Pop(1); pc_ = Pop(0); } break; // RTIcc
        default:
            if (trace) std::printf("[DSP] unknown opcode %04x at %04x\n", op, pc_ - 1);
            break;
        }
        HandleLoop();
        return;
    }
    if (op < 0x0800u) { // ADDIS / CMPIS
        const int r = int((op >> 8) & 1u);
        int64_t a = Acc(r), b = int64_t(int8_t(op & 0xFFu)) << 16;
        if (op < 0x0600u) { int64_t res = a + b; SetAcc(r, res); res = Acc(r); Flags64(res, uint64_t(a) > uint64_t(res), (((a ^ res) & (b ^ res)) >> 39) & 1); }
        else { int64_t res = Sext40(a - b); Flags64(res, uint64_t(a) >= uint64_t(res), (((a ^ res) & (-b ^ res)) >> 39) & 1); }
        HandleLoop();
        return;
    }
    { // LRIS
        const uint32_t reg = AXL0 + ((op >> 8) & 7u);
        WriteReg(reg, uint16_t(int16_t(int8_t(op & 0xFFu))));
        ExtendAcc(reg);
        HandleLoop();
    }
}

// ---------------------------------------------------------------- disassembler

std::string DspCore::Disassemble(const uint16_t* code, uint32_t pc, uint32_t& size) {
    static const char* regNames[32] = { "ar0", "ar1", "ar2", "ar3", "ix0", "ix1", "ix2", "ix3", "wr0", "wr1", "wr2", "wr3",
        "st0", "st1", "st2", "st3", "ac0.h", "ac1.h", "cr", "sr", "prod.l", "prod.m1", "prod.h", "prod.m2",
        "ax0.l", "ax1.l", "ax0.h", "ax1.h", "ac0.l", "ac1.l", "ac0.m", "ac1.m" };
    static const char* ccNames[16] = { "ge", "l", "g", "le", "nz", "z", "nc", "c", "x8", "x9", "xa", "xb", "lnz", "lz", "o", "" };
    struct Row { uint16_t op, mask; const char* name; };
    static const Row rows[] = {
        {0x0000,0xFFFC,"nop"},{0x0004,0xFFFC,"dar"},{0x0008,0xFFFC,"iar"},{0x000C,0xFFFC,"subarn"},{0x0010,0xFFF0,"addarn"},{0x0021,0xFFFF,"halt"},
        {0x02D0,0xFFF0,"ret"},{0x02F0,0xFFF0,"rti"},{0x02B0,0xFFF0,"call"},{0x0270,0xFFF0,"if"},{0x0290,0xFFF0,"j"},{0x1700,0xFF10,"jr"},{0x1710,0xFF10,"callr"},
        {0x0040,0xFFE0,"loop"},{0x0060,0xFFE0,"bloop"},{0x1000,0xFF00,"loopi"},{0x1100,0xFF00,"bloopi"},
        {0x0080,0xFFE0,"lri"},{0x00C0,0xFFE0,"lr"},{0x00E0,0xFFE0,"sr"},{0x1600,0xFF00,"si"},{0x2000,0xF800,"lrs"},{0x2800,0xF800,"srs"},
        {0x0200,0xFEFF,"addi"},{0x0220,0xFEFF,"xori"},{0x0240,0xFEFF,"andi"},{0x0260,0xFEFF,"ori"},{0x0280,0xFEFF,"cmpi"},{0x02A0,0xFEFF,"andf"},{0x02C0,0xFEFF,"andcf"},
        {0x02CA,0xFFFF,"lsrn"},{0x02CB,0xFFFF,"asrn"},{0x0210,0xFEF0,"ilrr"},{0x0400,0xFE00,"addis"},{0x0600,0xFE00,"cmpis"},{0x0800,0xF800,"lris"},
        {0x1200,0xFFF8,"sbclr"},{0x1300,0xFFF8,"sbset"},{0x1400,0xFEC0,"lsl"},{0x1440,0xFEC0,"lsr"},{0x1480,0xFEC0,"asl"},{0x14C0,0xFEC0,"asr"},
        {0x1800,0xFF80,"lrr"},{0x1880,0xFF80,"lrrd"},{0x1900,0xFF80,"lrri"},{0x1980,0xFF80,"lrrn"},{0x1A00,0xFF80,"srr"},{0x1A80,0xFF80,"srrd"},{0x1B00,0xFF80,"srri"},{0x1B80,0xFF80,"srrn"},
        {0x1C00,0xFC00,"mrr"},
        {0x3000,0xFC80,"xorr"},{0x3400,0xFC80,"andr"},{0x3800,0xFC80,"orr"},{0x3C00,0xFE80,"andc"},{0x3E00,0xFE80,"orc"},{0x3080,0xFE80,"xorc"},{0x3280,0xFE80,"not"},
        {0x3480,0xFC80,"lsrnrx"},{0x3880,0xFC80,"asrnrx"},{0x3C80,0xFE80,"lsrnr"},{0x3E80,0xFE80,"asrnr"},
        {0x4000,0xF800,"addr"},{0x4800,0xFC00,"addax"},{0x4C00,0xFE00,"add"},{0x4E00,0xFE00,"addp"},{0x5000,0xF800,"subr"},{0x5800,0xFC00,"subax"},{0x5C00,0xFE00,"sub"},{0x5E00,0xFE00,"subp"},
        {0x6000,0xF800,"movr"},{0x6800,0xFC00,"movax"},{0x6C00,0xFE00,"mov"},{0x6E00,0xFE00,"movp"},{0x7000,0xFC00,"addaxl"},{0x7400,0xFE00,"incm"},{0x7600,0xFE00,"inc"},
        {0x7800,0xFE00,"decm"},{0x7A00,0xFE00,"dec"},{0x7C00,0xFE00,"neg"},{0x7E00,0xFE00,"movnp"},
        {0x8000,0xF700,"nx"},{0x8100,0xF700,"clr"},{0x8200,0xFF00,"cmp"},{0x8400,0xFF00,"clrp"},{0x8500,0xFF00,"tstprod"},{0x8600,0xFE00,"tstaxh"},
        {0x8A00,0xFF00,"m2"},{0x8B00,0xFF00,"m0"},{0x8C00,0xFF00,"clr15"},{0x8D00,0xFF00,"set15"},{0x8E00,0xFF00,"set16"},{0x8F00,0xFF00,"set40"},
        {0x9000,0xF700,"mul"},{0x9100,0xF700,"asr16"},{0x9200,0xF600,"mulmvz"},{0x9400,0xF600,"mulac"},{0x9600,0xF600,"mulmv"},
        {0xA000,0xE700,"mulx"},{0xA100,0xF700,"abs"},{0xB100,0xF700,"tst"},{0xA200,0xE600,"mulxmvz"},{0xA400,0xE600,"mulxac"},{0xA600,0xE600,"mulxmv"},
        {0xC000,0xE700,"mulc"},{0xC100,0xE700,"cmpar"},{0xC200,0xE600,"mulcmvz"},{0xC400,0xE600,"mulcac"},{0xC600,0xE600,"mulcmv"},
        {0xE000,0xFC00,"maddx"},{0xE400,0xFC00,"msubx"},{0xE800,0xFC00,"maddc"},{0xEC00,0xFC00,"msubc"},
        {0xF000,0xFE00,"lsl16"},{0xF200,0xFE00,"madd"},{0xF400,0xFE00,"lsr16"},{0xF600,0xFE00,"msub"},{0xF800,0xFC00,"addpaxz"},{0xFC00,0xFE00,"clrl"},{0xFE00,0xFE00,"movpz"},
    };
    const uint16_t op = code[pc];
    size = InsnSize(op);
    const uint16_t imm = size == 2 ? code[pc + 1] : 0;
    char buf[160];
    const Row* row = nullptr;
    for (const Row& r : rows) if ((op & r.mask) == r.op) { row = &r; break; }
    if (!row) { std::snprintf(buf, sizeof(buf), ".word %04x", op); return buf; }
    std::string s = row->name;
    auto add = [&](const char* fmt, auto... args) { std::snprintf(buf, sizeof(buf), fmt, args...); s += buf; };
    const uint32_t hi = op >> 12;
    if (hi >= 3) {
        add(" %04x", op & 0x0F00u);
        const uint32_t ext = hi == 3 ? (op & 0x7Fu) : (op & 0xFFu);
        if (ext >= 0xC0) add("  'ld%s%s %02x", (ext & 4) ? "n" : "", (ext & 8) ? "m" : "", ext);
        else if (ext >= 0x80) add("  '%s%s%s %s,%s", (ext & 2) ? "sl" : "ls", (ext & 4) ? "n" : "", (ext & 8) ? "m" : "", regNames[24 + ((ext >> 4) & 3)], regNames[30 + (ext & 1)]);
        else if (ext >= 0x40) add("  'l%s %s,@ar%u", (ext & 4) ? "n" : "", regNames[24 + ((ext >> 3) & 7)], ext & 3u);
        else if (ext >= 0x20) add("  's%s @ar%u,%s", (ext & 4) ? "n" : "", ext & 3u, regNames[28 + ((ext >> 3) & 3)]);
        else if (ext >= 0x10) add("  'mv %s,%s", regNames[24 + ((ext >> 2) & 3)], regNames[28 + (ext & 3)]);
        else if (ext >= 0x04) add("  '%s ar%u", (ext >> 2) == 1 ? "dr" : (ext >> 2) == 2 ? "ir" : "nr", ext & 3u);
        return s;
    }
    const std::string n = row->name;
    if (n == "lri") add(" %s, #%04x", regNames[op & 31], imm);
    else if (n == "lr") add(" %s, @%04x", regNames[op & 31], imm);
    else if (n == "sr") add(" @%04x, %s", imm, regNames[op & 31]);
    else if (n == "si") add(" @%04x, #%04x", uint16_t(int16_t(int8_t(op & 0xFF))), imm);
    else if (n == "lrs") add(" %s, @%02x", regNames[24 + ((op >> 8) & 7)], op & 0xFFu);
    else if (n == "srs") add(" @%02x, %s", op & 0xFFu, regNames[24 + ((op >> 8) & 7)]);
    else if (n == "lris") add(" %s, #%02x", regNames[24 + ((op >> 8) & 7)], op & 0xFFu);
    else if (n == "j" || n == "call") { s += ccNames[op & 15]; add(" %04x", imm); }
    else if (n == "ret" || n == "rti" || n == "if") s += ccNames[op & 15];
    else if (n == "jr" || n == "callr") { s += ccNames[op & 15]; add(" %s", regNames[(op >> 5) & 7]); }
    else if (n == "loop") add(" %s", regNames[op & 31]);
    else if (n == "bloop") add(" %s, %04x", regNames[op & 31], imm);
    else if (n == "loopi") add(" #%02x", op & 0xFFu);
    else if (n == "bloopi") add(" #%02x, %04x", op & 0xFFu, imm);
    else if (n == "mrr") add(" %s, %s", regNames[(op >> 5) & 31], regNames[op & 31]);
    else if (n.rfind("lrr", 0) == 0) add(" %s, @ar%u", regNames[op & 31], (op >> 5) & 3u);
    else if (n.rfind("srr", 0) == 0) add(" @ar%u, %s", (op >> 5) & 3u, regNames[op & 31]);
    else if (n == "ilrr") add(" ac%u.m, @ar%u mode%u", (op >> 8) & 1u, op & 3u, (op >> 2) & 3u);
    else if (n == "addis" || n == "cmpis") add(" ac%u, #%02x", (op >> 8) & 1u, op & 0xFFu);
    else if (n == "sbclr" || n == "sbset") add(" #%u", op & 7u);
    else if (n == "lsl" || n == "lsr" || n == "asl" || n == "asr") add(" ac%u, #%u", (op >> 8) & 1u, op & 0x3Fu);
    else if (size == 2) add(" ac%u, #%04x", (op >> 8) & 1u, imm);
    else if (n == "dar" || n == "iar" || n == "subarn") add(" ar%u", op & 3u);
    else if (n == "addarn") add(" ar%u, ix%u", op & 3u, (op >> 2) & 3u);
    return s;
}

} // namespace console
