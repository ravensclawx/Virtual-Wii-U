#include "debug/switches.h"
#include "host/platform.h"
#include <cstdlib>
#include "console/latte/gpu/gpu.h"
#include <unordered_set>
#include <unordered_map>
#include "console/memory.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace console {

LatteGpu::LatteGpu(Bus& bus)
    : bus_(bus),
      rlcUcode_(4096, 0),
      pfpUcode_(4096, 0),
      meUcode_(8192, 0),
      uvd_(bus) {
    threaded_ = debug::Value("gpu.sync") == nullptr;
    // A shader the host has not cached takes it 100 ms and more to build. The real chip has no such
    // step, so the guest CPUs keep their access to the registers during it; they see the GPU where it
    // is, part-way through the draw that needs the shader.
    if (debug::Value("gpu.build.locked") == nullptr) {
        renderer_.slowWork_ = [this](bool begin) {
            if (!onWorker_) return;
            if (begin) { building_ = true; mu_.unlock(); }
            else { mu_.lock(); building_ = false; }
        };
    }
    uvd_.raiseIrq = [this] { RaiseIhInterrupt(124u, 0u); };   // interrupt source 124: video decoder
}

LatteGpu::~LatteGpu() {
    if (worker_.joinable()) {
        { std::lock_guard<std::mutex> lk(kickMu_); quit_ = true; }
        kickCv_.notify_one();
        worker_.join();
    }
}

void LatteGpu::WorkerMain() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(kickMu_);
            kickCv_.wait(lk, [&] { return kick_ || quit_; });
            if (quit_) return;
            kick_ = false;
        }
        const auto t0 = std::chrono::steady_clock::now();
        mu_.lock();
        onWorker_ = true;
        ProcessRingBuffer();
        // A frame was handed to the display: submit what is recorded so the GPU starts on it now (no waiting).
        const bool flipped = flipPending_.exchange(false);
        if (flipped) renderer_.SubmitFrame();
        onWorker_ = false;
        mu_.unlock();
        const uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        workerBusyNs_.fetch_add(ns, std::memory_order_relaxed);
        static const bool s_hitch = debug::Value("hitch") != nullptr;
        if (s_hitch) {   // a frame's worth of GPU-thread work that took most of a display refresh: say what was in it
            static uint64_t frameNs = 0, maxNs = 0, d0 = 0, u0 = 0, ub0 = 0, r0 = 0, h0 = 0, f0[8] = {};
            static double w0 = 0;
            frameNs += ns;
            if (ns > maxNs) maxNs = ns;
            if (flipped) {
                const uint64_t d = renderer_.drawsExecuted();
                if (frameNs > 12000000u) {
                    std::printf("[HITCH] GPU thread: %.1f ms of work for one frame (longest run %.1f ms): %llu draws, waited %.1f ms for the host GPU "
                                "(%llu readback, %llu target upload, %llu ring), %llu textures converted (%.1f MiB), %llu changed, %.1f MiB hashed\n",
                                double(frameNs) / 1e6, double(maxNs) / 1e6, (unsigned long long)(d - d0), (renderer_.gpuWaitSecs_ - w0) * 1e3,
                                (unsigned long long)(renderer_.flushReasons_[2] - f0[2]), (unsigned long long)(renderer_.flushReasons_[5] - f0[5]),
                                (unsigned long long)(renderer_.flushReasons_[6] - f0[6]),
                                (unsigned long long)(renderer_.texUploads_ - u0), double(renderer_.texUploadBytes_ - ub0) / 1048576.0,
                                (unsigned long long)(renderer_.texReuploads_ - r0), double(renderer_.texHashBytes_ - h0) / 1048576.0);
                }
                frameNs = maxNs = 0; d0 = d; u0 = renderer_.texUploads_; ub0 = renderer_.texUploadBytes_; r0 = renderer_.texReuploads_;
                h0 = renderer_.texHashBytes_; w0 = renderer_.gpuWaitSecs_;
                for (int i = 0; i < 8; i++) f0[i] = renderer_.flushReasons_[i];
            }
        }
    }
}

uint32_t LatteGpu::ReadReg(uint32_t offset) {
    if (Uvd::Owns(offset)) return uvd_.Read(offset);
    switch (offset) {
    // R700 Interrupt Handler (IH) Ring Buffer (0x3E00..0x3E18)
    case 0x3E00: return ihRbCntl_;
    case 0x3E04: return ihRbBase_;
    case 0x3E08: return ihRbRptr_;
    case 0x3E0C: return ihRbWptr_;
    case 0x3E14: return ihRbWptrAddrLo_;
    case 0x3E18: return ihCntl_;
    case 0x3E20: return 0x00000005u; // IH_STATUS: bit 0 = IH_IDLE | bit 2 = INPUT_IDLE
    // RLC microcode port (tcl_rlc.cpp)
    case 0x3F2C: return rlcUcodeAddr_;
    case 0x3F30: {
        uint32_t idx = rlcUcodeAddr_++;
        return (idx < rlcUcode_.size()) ? rlcUcode_[idx] : 0u;
    }
    // CP PFP microcode port
    case 0xC150: return pfpUcodeAddr_;
    case 0xC154: {
        uint32_t idx = pfpUcodeAddr_++;
        return (idx < pfpUcode_.size()) ? pfpUcode_[idx] : 0u;
    }
    // CP ME microcode port
    case 0xC158: return meUcodeRAddr_;
    case 0xC15C: return meUcodeWAddr_;
    case 0xC160: {
        uint32_t idx = meUcodeRAddr_++;
        return (idx < meUcode_.size()) ? meUcode_[idx] : 0u;
    }
    // CP Ring Buffer
    case 0xC100: return cpRbBase_;
    case 0xC104: return cpRbCntl_;
    case 0xC10C: return cpRbRptrAddr_;
    case 0xC114: return cpRbWptr_;
    case 0xC118:
    case 0x8700: return cpRbRptr_;
    // R700 DMA Ring Buffer (0xD000..0xD02C)
    case 0xD000: return dmaRbCntl_;
    case 0xD004: return dmaRbBase_;
    case 0xD008: return dmaRbRptr_;
    case 0xD00C: return dmaRbWptr_;
    case 0xD01C: return dmaRbRptrAddr_;
    case 0xD034: return 0x00000001u; // DMA_STATUS_REG: bit 0 = DMA_IDLE
    // GPU status registers (report idle/ready)
    case 0x8010: // GRBM_STATUS
    case 0x8014: // GRBM_STATUS2
    case 0x0E50: // SRBM_STATUS
        return 0;
    // Display Controller update status (bit 16 = surface update pending -> 0 = done)
    case 0x6170: // D1GRPH_UPDATE
    case 0x6970: // D2GRPH_UPDATE
        return regs_[offset] & ~0x00010000u;
    // Display Controller D1/D2 blank/mode ready (bit 1 = ready/locked when bit 0 set)
    case 0x64A0:
    case 0x6CA0:
        return regs_[offset] | ((regs_[offset] & 1u) ? 2u : 0u);
    // D1/D2 CRTC blank control (bit 16 = current blank state matches enable)
    case 0x6070:
    case 0x6870:
        return regs_[offset] | 0x00010000u;
    // D1/D2 CRTC status (bit 0 = in VBLANK)
    case 0x609C:
    case 0x689C:
        return regs_[offset] | 0x00000001u;
    // D1/D2 surface/LUT update ready (bit 8 = ready)
    case 0x6154:
    case 0x6954:
    case 0x61B8:
    case 0x69B8:
        return regs_[offset] | 0x00000100u;
    default: {
        auto it = regs_.find(offset);
        uint32_t v = (it != regs_.end()) ? it->second : 0u;
        static std::unordered_map<uint32_t, uint32_t> s_rdCnt;
        if (s_rdCnt[offset]++ < 2) {
            std::printf("[GPU RD] +0x%05x -> 0x%08x\n", offset, v);
        }
        return v;
    }
    }
}

void LatteGpu::WriteReg(uint32_t offset, uint32_t val) {
    if (Uvd::Owns(offset)) { uvd_.Write(offset, val); return; }
    switch (offset) {
    // R700 Interrupt Handler (IH) Ring Buffer (0x3E00..0x3E18)
    case 0x3E00: ihRbCntl_ = val; return;
    case 0x3E04: ihRbBase_ = val; return;
    case 0x3E08:
        ihRbRptr_ = val;
        { static uint32_t s_ihLog = 0; if (s_ihLog++ < 8) std::printf("[GPU-IH] TCL consumed IH_RB_RPTR <- 0x%x (wptr=0x%x)\n", val, ihRbWptr_); }
        return;
    case 0x3E0C: ihRbWptr_ = val; return;
    case 0x3E14: ihRbWptrAddrLo_ = val; return;
    case 0x3E18: ihCntl_ = val; return;
    case 0x3F2C: rlcUcodeAddr_ = val; return;
    case 0x3F30: {
        uint32_t idx = rlcUcodeAddr_++;
        if (idx < rlcUcode_.size()) rlcUcode_[idx] = val;
        return;
    }
    case 0xC150: pfpUcodeAddr_ = val; return;
    case 0xC154: {
        uint32_t idx = pfpUcodeAddr_++;
        if (idx < pfpUcode_.size()) pfpUcode_[idx] = val;
        return;
    }
    case 0xC158: meUcodeRAddr_ = val; return;
    case 0xC15C: meUcodeWAddr_ = val; meUcodeRAddr_ = val; return;
    case 0xC160: {
        uint32_t idx = meUcodeWAddr_++;
        if (idx < meUcode_.size()) meUcode_[idx] = val;
        return;
    }
    case 0xC100: cpRbBase_ = val; std::printf("[GPU-CP] CP_RB_BASE <- 0x%08x (phys 0x%08x)\n", val, val << 8); return;
    case 0xC104:
        cpRbCntl_ = val;
        if (val & 0x08000000u) cpRbRptr_ = 0; // RB_RPTR_WR_ENA / reset
        std::printf("[GPU-CP] CP_RB_CNTL <- 0x%08x\n", val);
        return;
    case 0xC10C: cpRbRptrAddr_ = val; std::printf("[GPU-CP] CP_RB_RPTR_ADDR <- 0x%08x\n", val); return;
    case 0xC118: cpRbRptr_ = val; return;
    case 0xC114: // CP_RB_WPTR: kick PM4 command processor!
        cpRbWptr_ = val;
        if (threaded_ && !onWorker_) {
            if (!worker_.joinable()) worker_ = std::thread([this] { WorkerMain(); });
            { std::lock_guard<std::mutex> lk(kickMu_); kick_ = true; }
            kickCv_.notify_one();
        } else if (!onWorker_) {
            ProcessRingBuffer();
        }
        return;
    // R700 DMA Ring Buffer (0xD000..0xD02C)
    case 0xD000:
        dmaRbCntl_ = val;
        if (val & 0x00001000u) dmaRbRptr_ = 0; // DMA_RPTR_WRITEBACK_ENABLE / reset
        std::printf("[GPU-DMA] DMA_RB_CNTL <- 0x%08x\n", val);
        return;
    case 0xD004:
        dmaRbBase_ = val;
        std::printf("[GPU-DMA] DMA_RB_BASE <- 0x%08x (phys 0x%08x)\n", val, val << 8);
        return;
    case 0xD008: dmaRbRptr_ = val; return;
    case 0xD01C:
        dmaRbRptrAddr_ = val;
        std::printf("[GPU-DMA] DMA_RB_RPTR_ADDR <- 0x%08x\n", val);
        return;
    case 0xD00C: // DMA_RB_WPTR: kick R700 DMA ring processor!
        dmaRbWptr_ = val;
        std::printf("[GPU-DMA] DMA_RB_WPTR <- 0x%08x (rptr=0x%08x)\n", val, dmaRbRptr_);
        ProcessDmaRingBuffer();
        return;
    default: {
        regs_[offset] = val;
        // Radeon R700 SCRATCH_REG0..7 (0x8500..0x851C) auto-mirror to SCRATCH_ADDR when SCRATCH_UMSK bit is set!
        if (offset >= 0x8500u && offset <= 0x851Cu && (offset & 3u) == 0) {
            uint32_t idx = (offset - 0x8500u) >> 2;
            uint32_t umsk = regs_[0x8540u];
            uint32_t saddr = regs_[0x8544u];
            if ((umsk & (1u << idx)) && saddr != 0) {
                bus_.Write32((saddr << 8) + idx * 4u, val);
            }
        }
        if (offset >= 0x6000u && offset < 0x7000u) {
            if (offset != 0x6110u && offset != 0x6910u) {
                // gpu.display.trace=1: every display controller register write
                static const bool s_trace = debug::Value("gpu.display.trace") != nullptr;
                if (s_trace) std::printf("[DISPLAY] +0x%05x <- 0x%08x\n", offset, val);
            }
            const uint32_t pipeOff = offset & 0x07FFu;
            const unsigned pipeIdx = (offset >= 0x6800u) ? 1u : 0u;
            const uint32_t lockReg = (pipeIdx ? 0x69ACu : 0x61ACu);
            // Latch overlay/alpha registers when D*OVL_UPDATE_LOCK (bit 16) is clear
            if (pipeOff == 0x1ACu || ((pipeOff >= 0x180u && pipeOff <= 0x1A8u) || (pipeOff >= 0x304u && pipeOff <= 0x30Cu))) {
                auto it = regs_.find(lockReg);
                const bool locked = (it != regs_.end()) && ((it->second & 0x00010000u) != 0);
                if (!locked) LatchOverlay(pipeIdx);
            }
        }
        if (offset == 0x6110u || offset == 0x6118u || offset == 0x6910u || offset == 0x6918u ||
            offset == 0x6184u || offset == 0x6984u) {
            const uint32_t base = val & ~0xFFu;
            if (base != 0u) {
                if (scanoutBases_.size() >= 16u && !scanoutBases_.count(base)) scanoutBases_.clear();
                scanoutBases_.insert(base);
            }
        }
        if (offset == 0x6110) { // D1GRPH_PRIMARY_SURFACE_ADDRESS written: one frame handed to the TV
            tvFlips_++;
            flipPending_ = true;
            if (threaded_ && !onWorker_ && worker_.joinable()) {
                { std::lock_guard<std::mutex> lk(kickMu_); kick_ = true; }
                kickCv_.notify_one();
            }
        }
        if (offset == 0x6110 || offset == 0x6910 || offset == 0x6100 || offset == 0x6900 ||
            offset == 0x8540 || offset == 0x8544) {
            // Timestamp surface handoffs at the register write, independent
            // of host presentation and the five-second FPS reporting window.
            static const bool traceFlips = debug::Value("gpu.flip.times") != nullptr;
            if (traceFlips && (offset == 0x6110 || offset == 0x6910)) {
                const auto now = std::chrono::steady_clock::now().time_since_epoch();
                const long long us = (long long)std::chrono::duration_cast<std::chrono::microseconds>(now).count();
                // Also which display refresh it falls in and how far into it (host time), to tell a
                // frame the guest itself missed from one the host delivered late.
                std::printf("[FLIP] %s %lld us vsync %llu +%lld us\n", offset == 0x6110 ? "TV" : "DRC", us,
                            (unsigned long long)DisplayRefreshes(), us - vsyncHostUs_);
            }
            std::printf("[GPU-REG] +0x%05x <- 0x%08x\n", offset, val);
        }
        return;
    }
    }
}

void LatteGpu::ProcessRingBuffer() {
    if (cpRbBase_ == 0) return;
    uint32_t rbBufSzLog2 = (cpRbCntl_ & 0x3Fu) + 1u;
    if (rbBufSzLog2 > 20u) return;
    uint32_t rbDwords = 1u << rbBufSzLog2;
    uint32_t rbMask = rbDwords - 1u;
    uint32_t basePhys = cpRbBase_ << 8;

    uint32_t safety = 0;
    while ((cpRbRptr_ & rbMask) != (cpRbWptr_ & rbMask) && safety++ < 65536u) {
        YieldToCpu();
        uint32_t hdr = bus_.Read32(basePhys + (cpRbRptr_ & rbMask) * 4u);
        cpRbRptr_ = (cpRbRptr_ + 1u) & rbMask;
        uint32_t type = hdr >> 30;
        if (type == 2u) {
            continue; // Type-2 NOP
        } else if (type == 3u) {
            uint32_t count = ((hdr >> 16) & 0x3FFFu) + 1u;
            std::vector<uint32_t> body(count);
            for (uint32_t i = 0; i < count; i++) {
                body[i] = bus_.Read32(basePhys + (cpRbRptr_ & rbMask) * 4u);
                cpRbRptr_ = (cpRbRptr_ + 1u) & rbMask;
            }
            ProcessPm4Packet(hdr, body.data(), count);
        } else if (type == 0u) {
            uint32_t count = ((hdr >> 16) & 0x3FFFu) + 1u;
            uint32_t regOff = (hdr & 0xFFFFu) * 4u;
            static uint32_t s_t0Log = 0;
            for (uint32_t i = 0; i < count; i++) {
                uint32_t v = bus_.Read32(basePhys + (cpRbRptr_ & rbMask) * 4u);
                cpRbRptr_ = (cpRbRptr_ + 1u) & rbMask;
                if (s_t0Log++ < 20)
                    std::printf("[GPU-PM4-T0] reg=+0x%05x <- 0x%08x\n", regOff + i * 4u, v);
                WriteReg(regOff + i * 4u, v);
            }
        }
    }
    renderer_.ResolveDeferredWrites(bus_); // before the read pointer shows the ring as drained
    if (cpRbRptrAddr_ != 0) {
        bus_.Write32(cpRbRptrAddr_ & ~3u, cpRbRptr_);
    }
}

void LatteGpu::ProcessIndirectBuffer(uint32_t basePhys, uint32_t dwords) {
    if (basePhys == 0 || dwords == 0 || dwords > 0x100000u) return;
    static uint32_t s_ibLog = 0;
    if (s_ibLog++ < 20) {
        std::printf("[GPU-IB] base=0x%08x dwords=%u\n", basePhys, dwords);
    }
    // The buffer is ordinary guest RAM: read it through one host pointer (words are big-endian).
    const uint8_t* host = bus_.GetPhysPtr(basePhys, dwords * 4u);
    auto word = [&](uint32_t idx) -> uint32_t {
        if (!host) return bus_.Read32(basePhys + idx * 4u);
        uint32_t v;
        std::memcpy(&v, host + size_t(idx) * 4u, 4);
        return __builtin_bswap32(v);
    };
    std::vector<uint32_t> body; // one allocation for the whole buffer; a nested buffer has its own
    uint32_t pos = 0;
    while (pos < dwords) {
        YieldToCpu();
        uint32_t hdr = word(pos);
        pos++;
        uint32_t type = hdr >> 30;
        if (type == 2u) {
            continue; // Type-2 NOP
        } else if (type == 3u) {
            uint32_t count = ((hdr >> 16) & 0x3FFFu) + 1u;
            if (pos + count > dwords) break;
            body.resize(count);
            for (uint32_t i = 0; i < count; i++) body[i] = word(pos + i);
            pos += count;
            ProcessPm4Packet(hdr, body.data(), count);
        } else if (type == 0u) {
            uint32_t count = ((hdr >> 16) & 0x3FFFu) + 1u;
            uint32_t regOff = (hdr & 0xFFFFu) * 4u;
            if (pos + count > dwords) break;
            for (uint32_t i = 0; i < count; i++) WriteReg(regOff + i * 4u, word(pos + i));
            pos += count;
        }
    }
}

void LatteGpu::ProcessPm4Packet(uint32_t hdr, const uint32_t* body, uint32_t count) {
    uint32_t itOp = (hdr >> 8) & 0xFFu;
    struct Pm4Trace { uint32_t op, count, b[6]; };
    static Pm4Trace s_trace[256];
    static uint32_t s_traceN = 0;
    {
        Pm4Trace& t = s_trace[s_traceN++ & 255u];
        t.op = itOp; t.count = count;
        for (uint32_t i = 0; i < 6; i++) t.b[i] = i < count ? body[i] : 0;
    }
    static uint32_t s_pm4Log = 0;
    if (s_pm4Log++ < 40) {
        std::printf("[GPU-PM4] hdr=0x%08x op=0x%02x cnt=%u b0=0x%08x b1=0x%08x b2=0x%08x b3=0x%08x\n",
                    hdr, itOp, count, count > 0 ? body[0] : 0, count > 1 ? body[1] : 0,
                    count > 2 ? body[2] : 0, count > 3 ? body[3] : 0);
    }
    // Register shadowing (GX2 context state): while enabled by IT_CONTEXT_CONTROL, every SET_*_REG is also written
    // to the shadow block last named by the matching LOAD_*_REG, which is what a later LOAD restores from.
    // Index: 0 config, 1 context, 2 ALU const, 3 resource, 4 sampler, 5 bool const, 6 loop const.
    static uint32_t s_shadowAddr[7] = {};
    static uint32_t s_shadowEnable = 0;
    auto shadowWrite = [&](uint32_t kind, uint32_t bit) {
        if (!s_shadowAddr[kind] || !(s_shadowEnable & (1u << bit)) || count < 2) return;
        uint32_t first = body[0] & 0xFFFFu;
        for (uint32_t i = 1; i < count; i++) bus_.Write32(s_shadowAddr[kind] + (first + i - 1u) * 4u, body[i]);
    };
    switch (itOp) {
    case 0x10: // IT_NOP
        break;
    case 0x28: // IT_CONTEXT_CONTROL: body[0] = load enables, body[1] = shadow enables (bit 31: update)
        if (count >= 2 && (body[1] & 0x80000000u)) s_shadowEnable = body[1] & 0x7FFFFFFFu;
        break;
    case 0x32: // IT_INDIRECT_BUFFER_PRIV
    case 0x3F: // IT_INDIRECT_BUFFER
        if (count >= 3) {
            ProcessIndirectBuffer(body[0] & ~3u, body[2] & 0xFFFFFu);
        }
        break;
    case 0x68: // IT_SET_CONFIG_REG
        if (count >= 1) {
            uint32_t base = 0x8000u + (body[0] & 0xFFFFu) * 4u;
            for (uint32_t i = 1; i < count; i++) WriteReg(base + (i - 1) * 4u, body[i]);
            shadowWrite(0, 0);
        }
        break;
    case 0x69: // IT_SET_CONTEXT_REG
        if (count >= 1) {
            uint32_t base = 0x28000u + (body[0] & 0xFFFFu) * 4u;
            for (uint32_t i = 1; i < count; i++) WriteReg(base + (i - 1) * 4u, body[i]);
            shadowWrite(1, 1);
        }
        break;
    case 0x6A: // IT_SET_ALU_CONST
        if (count >= 1) {
            uint32_t base = 0x30000u + (body[0] & 0xFFFFu) * 4u;
            for (uint32_t i = 1; i < count; i++) SetAluReg(base + (i - 1) * 4u, body[i]);
            shadowWrite(2, 2);
        }
        break;
    case 0x6B: // IT_SET_BOOL_CONST: SQ_BOOL_CONST_0..2 from 0x3E380 (pixel, vertex, geometry)
    case 0x6C: // IT_SET_LOOP_CONST: SQ_LOOP_CONST_n from 0x3E200 (32 pixel, 32 vertex, 32 geometry)
        if (count >= 1) {
            const uint32_t base = (itOp == 0x6Bu ? 0x3E380u : 0x3E200u) + (body[0] & 0xFFFFu) * 4u;
            static uint32_t s_log = 0;
            if (s_log++ < 6) std::printf("[GPU] %s constant %05x = %08x (%u words)\n", itOp == 0x6Bu ? "bool" : "loop", base, count > 1 ? body[1] : 0u, count - 1u);
            for (uint32_t i = 1; i < count; i++) if (base + (i - 1) * 4u < 0x3E400u) regs_[base + (i - 1) * 4u] = body[i];
            if (itOp == 0x6Bu) shadowWrite(5, 3); else shadowWrite(6, 4); // enable bits 3 and 4: by their place in the packet order (assumption)
        }
        break;
    case 0x6D: // IT_SET_RESOURCE
        if (count >= 1) {
            uint32_t base = 0x38000u + (body[0] & 0xFFFFu) * 4u;
            static uint32_t s_resLog = 0;
            if (s_resLog++ < 8 && count >= 8) {
                std::printf("[GPU-RES] idx=0x%x w0=%08x w1=%08x w2=%08x w3=%08x w4=%08x\n",
                            body[0], body[1], body[2], body[3], body[4], body[5]);
            }
            for (uint32_t i = 1; i < count; i++) regs_[base + (i - 1) * 4u] = body[i];
            shadowWrite(3, 5);
        }
        break;
    case 0x6E: // IT_SET_SAMPLER
        if (count >= 1) {
            uint32_t base = 0x3C000u + (body[0] & 0xFFFFu) * 4u;
            for (uint32_t i = 1; i < count; i++) regs_[base + (i - 1) * 4u] = body[i];
            shadowWrite(4, 6);
        }
        break;
    case 0x60: // IT_LOAD_CONFIG_REG
    case 0x61: // IT_LOAD_CONTEXT_REG
    case 0x62: // IT_LOAD_ALU_CONST
    case 0x63: // IT_LOAD_BOOL_CONST
    case 0x64: // IT_LOAD_LOOP_CONST
    case 0x65: // IT_LOAD_RESOURCE
    case 0x66: { // IT_LOAD_SAMPLER
        // Restore a block of registers from a shadow copy in memory (GX2SetContextState): body is the shadow
        // address followed by (first register index, count) ranges; the shadow is indexed by register index.
        static const bool s_noLoad = debug::Value("gpu.noloadreg") != nullptr; // debug: ignore the restores
        if (s_noLoad || count < 3) break;
        const uint32_t blockBase = (itOp == 0x60u) ? 0x8000u : (itOp == 0x61u) ? 0x28000u : (itOp == 0x62u) ? 0x30000u
                                 : (itOp == 0x63u) ? 0x3E380u : (itOp == 0x64u) ? 0x3E200u : (itOp == 0x65u) ? 0x38000u : 0x3C000u;
        const uint32_t shadow = body[0] & ~3u;
        const uint32_t first = (count & 1u) ? 1u : 2u; // an even count carries a high address word
        if (shadow == 0) break;
        s_shadowAddr[(itOp == 0x60u) ? 0 : (itOp == 0x61u) ? 1 : (itOp == 0x62u) ? 2 : (itOp == 0x63u) ? 5 : (itOp == 0x64u) ? 6 : (itOp == 0x65u) ? 3 : 4] = shadow;
        for (uint32_t i = first; i + 1 < count; i += 2) {
            uint32_t start = body[i] & 0xFFFFu, n = body[i + 1] & 0xFFFFu;
            if (n > 0x4000u) break;
            for (uint32_t j = start; j < start + n; j++) {
                uint32_t v = bus_.Read32(shadow + j * 4u);
                if (itOp == 0x60u || itOp == 0x61u) WriteReg(blockBase + j * 4u, v);
                else if (itOp == 0x63u || itOp == 0x64u) { if (blockBase + j * 4u < 0x3E400u) regs_[blockBase + j * 4u] = v; }
                else SetAluReg(blockBase + j * 4u, v);
            }
        }
        break;
    }
    case 0x6F: // IT_SET_CTL_CONST: control constants from 0x3CFF0 (0 = SQ_VTX_BASE_VTX_LOC, 1 = SQ_VTX_START_INST_LOC)
        for (uint32_t j = 1; j < count; j++) {
            const uint32_t idx = body[0] + j - 1u;
            if (idx < 2u) ctlConst_[idx] = body[j];
        }
        if (count >= 2 && (body[1] != 0u) && body[0] < 2u) {
            static uint32_t s_n = 0;
            if (s_n++ < 4) std::printf("[GPU-CTLCONST] %u = %u\n", body[0], body[1]);
        }
        break;
    case 0x43: // IT_SURFACE_SYNC: TC_ACTION_ENA, size and base in 256-byte units
        if (count >= 3 && (body[0] & (1u << 23)))
            renderer_.SyncTextureCache(body[2] << 8, uint64_t(body[1]) << 8);
        break;
    case 0x46: { // IT_EVENT_WRITE (logged per event type; queries are not modelled yet)
        static uint32_t s_n[64] = {};
        const uint32_t ev = count ? (body[0] & 0x3Fu) : 0x3Fu;
        if (s_n[ev]++ < 3) std::printf("[GPU-EVENT] type=0x%02x cnt=%u b0=%08x b1=%08x b2=%08x db_ctl=%08x\n", ev, count,
                                       count > 0 ? body[0] : 0, count > 1 ? body[1] : 0, count > 2 ? body[2] : 0, regs_[0x28D0Cu]);
        break;
    }
    case 0x2A: // IT_INDEX_TYPE
        // VGT_DMA_INDEX_TYPE: INDEX_TYPE (bits 0-1: 0 = 16-bit, 1 = 32-bit), SWAP_MODE (bits 2-3: 0 = none,
        // 1 = bytes within 16 bits, 2 = bytes within 32 bits). The chip is little-endian, so SWAP_MODE none
        // means the indices lie in memory low byte first.
        if (count >= 1) {
            indexType_ = body[0] & 3u;
            indexSwap_ = (body[0] >> 2) & 3u;
            static uint32_t s_seen = 0;
            if (!(s_seen & (1u << (body[0] & 15u)))) { s_seen |= 1u << (body[0] & 15u); std::printf("[GPU-INDEXTYPE] %08x\n", body[0]); }
        }
        break;
    case 0x27: // IT_DRAW_INDEX_2
    case 0x2D: // IT_DRAW_INDEX_AUTO
    case 0x2E: { // IT_DRAW_INDEX_IMMD
        uint32_t cb0Base = regs_[0x28040u] << 8;
        uint32_t cb0Size = regs_[0x28060u];
        uint32_t cb0Info = regs_[0x280A0u];
        uint32_t cbCtrl  = regs_[0x28808u];
        uint32_t fsStart = regs_[0x28894u] << 8;
        uint32_t vsStart = regs_[0x28858u] << 8;
        uint32_t psStart = regs_[0x28840u] << 8;
        uint32_t vtxCnt  = (itOp == 0x27u) ? (count > 3 ? body[3] : 0) : (count > 0 ? body[0] : 0);
        uint32_t idxAddr = (itOp == 0x27u && count > 1) ? body[1] : 0u;
        // VGT_GS_MODE: a geometry program between the vertex program (then at SQ_PGM_START_ES) and the rasteriser;
        // the program at SQ_PGM_START_VS is then the one that copies the geometry program's output (shader.h).
        // NOT MODELLED: the modes other than 3 ("scenario G", the one the driver library uses) and the compute
        // modes (bits 14-15), which also set it. Such a draw is left out, and said so once for each mode.
        const uint32_t gsMode = regs_[0x28A40u];
        const bool geo = (gsMode & 3u) != 0u;
        const uint32_t esStart = geo ? regs_[0x28880u] << 8 : 0u, gsStart = geo ? regs_[0x2886Cu] << 8 : 0u;
        if (geo && ((gsMode & 3u) != 3u || (gsMode & 0xC004u) != 0u || esStart == 0u || gsStart == 0u)) {
            static uint32_t s_gsSeen[4], s_gsN = 0;
            bool seen = false;
            for (uint32_t i = 0; i < s_gsN; i++) seen |= (s_gsSeen[i] == gsMode);
            if (!seen && s_gsN < 4u) {
                s_gsSeen[s_gsN++] = gsMode;
                std::printf("[GPU] NOT MODELLED: a draw with VGT_GS_MODE %08x (vertex program %08x, geometry %08x, copy %08x): "
                            "such draws are left out\n", gsMode, esStart, gsStart, vsStart);
            }
            break;
        }
        static uint32_t s_drawLog = 0;
        if (s_drawLog++ < 25) {
            std::printf("[GPU-DRAW] op=0x%02x vtx=%u cb0=0x%08x size=0x%08x info=0x%08x ctrl=0x%08x fs=0x%08x vs=0x%08x ps=0x%08x\n",
                        itOp, vtxCnt, cb0Base, cb0Size, cb0Info, cbCtrl, fsStart, vsStart, psStart);
        }
        // Linear surfaces (RGBA8, FMT_8, FMT_8_8 — e.g. Wii U Chat I420 capture planes) can be
        // consumed directly by the CPU after a fence. Track actual GPU writes, coalescing draws
        // to the same base. A later tiled use of that base supersedes the linear view.
        auto trackWrite = [&](uint32_t base, uint32_t info) {
            const uint32_t fmt = (info >> 2) & 63u;
            if (((info >> 8) & 15u) <= 1 && (fmt == 26u || fmt == 1u || fmt == 7u))
                pendingLinearWrites_.insert(base);
            else if (!pendingLinearWrites_.empty())
                pendingLinearWrites_.erase(base);
        };
        // A D32 fill can initialize storage later bound as RGBA8. Defer that
        // view until needed so ordinary depth clears don't allocate colour images.
        auto useDepthFill = [&](uint32_t base, uint32_t pitch, uint32_t height) {
            auto it = pendingDepthFills_.find(base);
            if (it == pendingDepthFills_.end()) return;
            const auto fill = it->second;
            pendingDepthFills_.erase(it);
            if (pitch != fill.pitch || height != fill.height) return;
            float rgba[4];
            for (int k = 0; k < 4; ++k) rgba[k] = float((fill.bits >> (8 * k)) & 255u) / 255.0f;
            renderer_.InvalidateRenderTarget(base);
            if (renderer_.GpuClear(base, pitch == 864u ? 854u : pitch, height, pitch, 26u, false, rgba)) {
                linearCbBases_.insert(base);
                renderer_.NotifyColorBufferWritten(base);
            } else if (auto* ptr = bus_.GetPhysPtr(base, pitch * height * 4u)) {
                for (size_t i = 0; i < size_t(pitch) * height; ++i)
                    std::memcpy(ptr + i * 4, &fill.bits, 4);
                renderer_.NotifyColorBufferWritten(base, pitch, height);
            }
        };
        if (!pendingDepthFills_.empty()) {
            if (regs_[0x28800u] & 4u) pendingDepthFills_.erase(regs_[0x2800Cu] << 8);
            if (((cb0Info >> 2) & 63u) == 26u) {
                const uint32_t pitch = ((cb0Size & 1023u) + 1u) * 8u;
                useDepthFill(cb0Base, pitch, ((cb0Size >> 10 & 0xfffffu) + 1u) * 64u / pitch);
            }
        }
        // CB_COLOR_CONTROL special operation 7 (resolve box): the chip copies colour target 0 into colour
        // target 1 instead of drawing. GX2CopyColorBufferToScanBuffer uses it when the colour buffer already
        // has the scan buffer's size and format (Mii Maker); the Wii U Menu uses a textured draw instead.
        // It is also how a multisampled target is turned into a plain one. The renderer averages the samples at the
        // end of every pass, so the copy is pixel for pixel in both uses.
        // NOT DONE: the copy takes the whole of the part both surfaces have, not the rectangle drawn.
        if (((cbCtrl >> 4) & 7u) == 7u) {
            uint32_t cb1Base = regs_[0x28044u] << 8;
            uint32_t cb1Size = regs_[0x28064u];
            auto dims = [](uint32_t size, uint32_t& pitch, uint32_t& w, uint32_t& h) {
                pitch = ((size & 0x3FFu) + 1u) * 8u;
                uint32_t sliceTiles = ((size >> 10) & 0xFFFFFu) + 1u;
                h = sliceTiles * 64u / pitch;
                w = (pitch == 864u) ? 854u : pitch;
            };
            uint32_t sp, sw, sh, dp, dw, dh;
            dims(cb0Size, sp, sw, sh);
            dims(cb1Size, dp, dw, dh);
            if (cb0Base != 0 && cb1Base != 0 && cb1Base != cb0Base && dp <= 8192u && dh <= 8192u && sp <= 8192u && sh <= 8192u) {
                if (renderer_.GpuBlit(cb1Base, dw, dh, dp, (regs_[0x280A4u] >> 2) & 0x3Fu, cb0Base, sw, sh, true)) {
                    trackWrite(cb1Base, regs_[0x280A4u]);
                    linearCbBases_.insert(cb1Base);
                    renderer_.NotifyColorBufferWritten(cb1Base);
                } else {
                    // Source is not held by the renderer: copy the guest memory.
                    renderer_.FlushRenderTarget(bus_, cb0Base);
                    const uint8_t* src = bus_.GetPhysPtr(cb0Base, sp * sh * 4u);
                    uint8_t* dst = bus_.GetPhysPtr(cb1Base, dp * dh * 4u);
                    if (src && dst) {
                        uint32_t w = std::min(sw, dw), h = std::min(sh, dh);
                        for (uint32_t y = 0; y < h; y++) std::memcpy(dst + y * dp * 4u, src + y * sp * 4u, w * 4u);
                        linearCbBases_.insert(cb1Base);
                        renderer_.NotifyColorBufferWritten(cb1Base, dp, dh);
                        renderer_.InvalidateRenderTarget(cb1Base);
                    }
                }
            }
            break;
        }
        // Stream-out (VGT_STRMOUT_EN, buffer enables in VGT_STRMOUT_BUFFER_EN): the vertex shader's
        // MEM_STREAM writes go into the guest's buffer, one record of VGT_STRMOUT_VTX_STRIDE dwords per
        // vertex, at the buffer's current offset. Smash skins its models this way and then draws from
        // the buffer. A draw that writes several buffers is run once for each (the registers of buffer n are 0x10 * n on).
        if ((regs_[0x28AB0u] & 1u) != 0 && (regs_[0x28B20u] & 0xFu) != 0 && vsStart != 0) {
          for (uint32_t sb = 0; sb < 4u; sb++) {
            if (!(regs_[0x28B20u] & (1u << sb))) continue;
            host::R700DrawState so{};
            host::StreamOutResult res;
            res.buffer = sb;
            so.itOp = itOp;
            so.vtxCount = vtxCnt;
            so.primType = regs_[0x8958u] & 0x3Fu;
            so.indexType = indexType_;
            so.indexSwap = indexSwap_;
            so.indexAddr = idxAddr;
            so.fsAddr = fsStart;
            so.vsAddr = vsStart;
            so.regs = &regs_;
            so.aluConsts = aluConst_;
            so.linearCbBases = &linearCbBases_;
            so.streamOut = &res;
            so.esAddr = esStart;
            so.gsAddr = gsStart;
            so.baseVertex = ctlConst_[0];
            if (geo) { so.numInstances = numInstances_; so.startInstance = ctlConst_[1]; }
            if (geo && so.primType == 0) so.primType = 4u;
            const uint32_t strideDw = regs_[0x28AD4u + sb * 0x10u], sizeDw = regs_[0x28AD0u + sb * 0x10u], base = regs_[0x28AD8u + sb * 0x10u] << 8;
            do { // (more than once only for a geometry draw the renderer does in parts)
            so.geoFirstPrim = res.nextPrim;
            res.nextPrim = 0;
            res.count = 0;
            if (renderer_.ExecuteDraw(bus_, so) && strideDw != 0) {
                uint32_t n = res.count;
                if (soOffsetDw_[sb] >= sizeDw) n = 0;
                else n = std::min(n, (sizeDw - soOffsetDw_[sb]) / strideDw); // the chip stops at the end of the buffer
                n -= n % res.perPrim; // and writes whole primitives only
                uint8_t* dst = n ? bus_.GetPhysPtr(base + soOffsetDw_[sb] * 4u, n * strideDw * 4u) : nullptr;
                if (dst) {
                    const uint32_t dwPer = std::min(strideDw, 32u);
                    // Copy each contiguous run directly from shared memory. Leave holes
                    // in the guest record unchanged when the shader exports a sparse mask.
                    uint32_t mask = res.dwordMask & (0xffffffffu >> (32u - dwPer));
                    while (mask) {
                        const uint32_t start = std::countr_zero(mask);
                        const uint32_t len = std::countr_one(mask >> start);
                        for (uint32_t i = 0; i < n; ++i) {
                            std::memcpy(dst + (size_t(i) * strideDw + start) * 4u,
                                        res.dwords.data() + size_t(i) * 32u + start, len * 4u);
                        }
                        mask &= mask + (1u << start);
                    }
                    soOffsetDw_[sb] += n * strideDw;
                }
            } else {
                static uint32_t s_soFail = 0;
                if (s_soFail++ < 6) std::printf("[GPU] stream-out draw not executed: buffer %u vs=%08x vtx=%u prim=%u stride=%u\n", sb, vsStart, vtxCnt, so.primType, strideDw);
            }
            } while (res.nextPrim != 0u);
          }
            if (regs_[0x28810u] & (1u << 22)) break; // PA_CL_CLIP_CNTL RASTERISER_DISABLE: nothing is drawn
        }
        bool renderedGpu = false;
        // 64/128-bit integer targets: GPU texture compression passes (Mii face textures), handled by the renderer.
        const uint32_t cb0FmtId = (cb0Info >> 2) & 0x3Fu;
        const bool isCompressCb = (cb0FmtId == 31u || cb0FmtId == 34u);
        static const bool s_cpuBlits = debug::Value("gpu.shader.blits") == nullptr; // gpu.shader.blits=1: send clears/blits through the shader path (broken)
        // CB_COLOR_SIZE is legitimately 0 for an 8x8 surface (pitch 8, one slice tile): go by the format instead.
        const bool cb0Bound = cb0Base != 0 && (cb0Size != 0 || ((cb0Info >> 2) & 0x3Fu) != 0);
        if (cb0Bound && vsStart != 0 && psStart != 0 &&
            (!s_cpuBlits || itOp == 0x27u || vtxCnt > 4u || fsStart != 0u || isCompressCb || geo)) {
            uint32_t dstPitch = ((cb0Size & 0x3FFu) + 1u) * 8u;
            uint32_t sliceTiles = ((cb0Size >> 10) & 0xFFFFFu) + 1u;
            uint32_t dstH = (dstPitch > 0) ? (sliceTiles * 64u / dstPitch) : 0u;
            host::R700DrawState ds{};
            ds.itOp = itOp;
            ds.vtxCount = vtxCnt;
            ds.numInstances = numInstances_;
            ds.primType = regs_[0x8958u] & 0x3Fu;
            if (ds.primType == 0) ds.primType = 4u;
            ds.indexType = indexType_;
            ds.indexSwap = indexSwap_;
            ds.baseVertex = ctlConst_[0];
            ds.startInstance = ctlConst_[1];
            ds.indexAddr = idxAddr;
            ds.cb0Base = cb0Base;
            ds.cb0Pitch = dstPitch;
            ds.cb0Width = (dstPitch == 864u) ? 854u : dstPitch;
            ds.cb0Height = dstH;
            ds.cb0Format = (cb0Info >> 2) & 0x3Fu;
            ds.cb0TileMode = (cb0Info >> 8) & 0xFu;
            ds.cb0Slice = regs_[0x28080u] & 0x7FFu;
            ds.cbColorCtrl = cbCtrl;
            ds.cbBlend0Ctrl = regs_[0x28780u];
            ds.dbDepthCtrl = regs_[0x28800u];
            ds.fsAddr = fsStart;
            ds.vsAddr = vsStart;
            ds.psAddr = psStart;
            ds.esAddr = esStart;
            ds.gsAddr = gsStart;
            ds.numPsInputs = regs_[0x286CCu] & 0x3Fu;
            for (uint32_t k = 0; k < 16u; k++) ds.psInputCntl[k] = regs_[0x28644u + k * 4u];
            ds.regs = &regs_;
            ds.aluConsts = aluConst_;
            ds.linearCbBases = &linearCbBases_;
            renderedGpu = renderer_.ExecuteDraw(bus_, ds);
            if (renderedGpu) {
                trackWrite(cb0Base, cb0Info);
                for (uint32_t extra : renderer_.ExtraTargetsWritten()) {
                    linearCbBases_.insert(extra);
                    for (uint32_t n = 1; n < 8u; n++) {
                        if ((regs_[0x28040u + n * 4u] << 8) == extra) {
                            trackWrite(extra, regs_[0x280A0u + n * 4u]);
                            break;
                        }
                    }
                }
                // Integer (compression) targets are written to guest memory in the chip's layout, not mirrored.
                if (!isCompressCb) linearCbBases_.insert(cb0Base);
                renderer_.NotifyColorBufferWritten(cb0Base);
            }
        }
        if (!renderedGpu && vtxCnt > 6u) { // a real mesh that was not drawn: say so once per shader pair
            static std::unordered_set<uint64_t> s_seen;
            static std::unordered_map<uint64_t, uint32_t> s_cnt;
            uint64_t k = (uint64_t(vsStart) << 32) | psStart;
            s_cnt[k]++;
            if (s_seen.size() < 40 && s_seen.insert(k).second)
                std::printf("[GPU-NODRAW] op=0x%02x vtx=%u prim=%u cb0=0x%08x size=0x%08x info=0x%08x vs=0x%08x ps=0x%08x fs=0x%08x bound=%d\n",
                            itOp, vtxCnt, regs_[0x8958u] & 0x3Fu, cb0Base, cb0Size, cb0Info, vsStart, psStart, fsStart, int(cb0Bound));
        }
        if (uint32_t f = (cb0Info >> 2) & 0x3Fu; f == 31u || f == 34u || f == 29u) {
            static uint32_t s_intLog = 0;
            if (s_intLog == 0 || s_intLog == 16) {
                for (uint32_t i = (s_traceN > 256u ? s_traceN - 256u : 0u); i < s_traceN; i++) {
                    const Pm4Trace& t = s_trace[i & 255u];
                    std::printf("[PM4-TRACE] op=0x%02x cnt=%u %08x %08x %08x %08x %08x %08x\n", t.op, t.count, t.b[0], t.b[1], t.b[2], t.b[3], t.b[4], t.b[5]);
                }
            }
            if (s_intLog++ < 24)
                std::printf("[GPU-INTCB] op=0x%02x vtx=%u cb0=0x%08x size=0x%08x fmt=%u fs=0x%08x vs=0x%08x ps=0x%08x tex0=0x%08x gpu=%d\n",
                            itOp, vtxCnt, cb0Base, cb0Size, f, fsStart, vsStart, psStart, regs_[0x38008u] << 8, int(renderedGpu));
        }
        // Fullscreen clear or textured-quad blit into CB_COLOR0 (e.g. GX2ClearColor / GX2CopyColorBufferToScanBuffer / boot splash)
        if (!renderedGpu && !geo && !isCompressCb && cb0Base != 0 && cb0Size != 0 && (vtxCnt == 3 || vtxCnt == 4)) {
            uint32_t dstPitch = ((cb0Size & 0x3FFu) + 1u) * 8u;
            uint32_t sliceTiles = ((cb0Size >> 10) & 0xFFFFFu) + 1u;
            uint32_t dstH = (dstPitch > 0) ? (sliceTiles * 64u / dstPitch) : 0u;
            // Check whether the bound PS actually samples a texture (CF_TEX = 0x01)
            bool psUsesTex = false;
            if (psStart != 0) {
                for (uint32_t cf = 0; cf < 32u; cf++) {
                    uint32_t w1 = __builtin_bswap32(bus_.Read32(psStart + cf * 8u + 4u));
                    if (!((w1 >> 29) & 1u)) {
                        uint32_t cfInst = (w1 >> 23) & 0x7Fu;
                        if (cfInst == 0x01u) { psUsesTex = true; break; }
                        if ((w1 >> 21) & 1u) break; // EOP
                    }
                }
            }
            uint32_t w0 = regs_[0x38000u], w1 = regs_[0x38004u], w2 = regs_[0x38008u];
            uint32_t texAddr = w2 << 8;
            uint32_t texPitch = (((w0 >> 8) & 0x7FFu) + 1u) * 8u;
            uint32_t texW = ((w0 >> 19) & 0x1FFFu) + 1u;
            uint32_t texH = (w1 & 0x1FFFu) + 1u;
            uint32_t texTileMode = (w0 >> 3) & 0xFu;
            uint8_t* dstPtr = bus_.GetPhysPtr(cb0Base, dstPitch * dstH * 4u);
            if (dstPtr && dstPitch <= 8192 && dstH <= 8192) {
                // Prefer doing the clear / copy on the GPU so render targets stay resident
                // (the CPU path forces a readback of the source and a re-upload of the target).
                uint32_t dstW = (dstPitch == 864u) ? 854u : dstPitch;
                uint32_t cb0Fmt = (cb0Info >> 2) & 0x3Fu;
                uint32_t dbRenderCtrl = regs_[0x28D0Cu];
                bool depthClearEn = (dbRenderCtrl & 1u) != 0;
                uint32_t cbTargetMask = regs_.count(0x28238u) ? regs_[0x28238u] : 0xFu;
                bool colorWriteEn = (cbTargetMask & 0xFu) != 0;
                // The fullscreen quad path bypasses rasterization. An ALWAYS depth
                // write still fills D32 even when DB_RENDER_CONTROL.DEPTH_CLEAR_ENABLE
                // is off. The four screen positions are in VS constants 0..3.
                const uint32_t* pos = aluConst_ + 1024;
                const uint32_t z = pos[2];
                const uint32_t dbBase = regs_[0x2800Cu] << 8;
                // DB_DEPTH_INFO.FORMAT: 3 (8_24), 5 (8_24_FLOAT) and 7 (X24_8_32_FLOAT) have a stencil plane.
                const uint32_t dbFmt = regs_[0x28010u] & 7u;
                const bool dbStencil = dbFmt == 3u || dbFmt == 5u || dbFmt == 7u;
                // What this rectangle does to the stencil plane, as far as this stand-in reads it:
                //  - DB_RENDER_CONTROL.STENCIL_CLEAR_ENABLE (bit 1): filled with DB_STENCIL_CLEAR (0x28028);
                //  - or a stencil state that writes the reference value everywhere it draws (test on,
                //    function ALWAYS, operation on pass REPLACE, all write-mask bits, depth test off or
                //    ALWAYS): filled with the reference value of DB_STENCILREFMASK (0x28430).
                // Any other stencil state on such a rectangle is not carried out (part of the same stand-in).
                const uint32_t dbCtl = regs_[0x28800u], stRef = regs_[0x28430u];
                int stencilFill = -1;
                if (dbStencil && dbBase) {
                    if (dbRenderCtrl & 2u) stencilFill = int(regs_[0x28028u] & 0xFFu);
                    else if ((dbCtl & 1u) && ((dbCtl >> 8) & 7u) == 7u && ((dbCtl >> 14) & 7u) == 2u && ((stRef >> 16) & 0xFFu) == 0xFFu &&
                             (!(dbCtl & 2u) || ((dbCtl >> 4) & 7u) == 7u))
                        stencilFill = int(stRef & 0xFFu);
                }
                if ((dbCtl & 1u) && dbStencil) {
                    static uint32_t s_stLog = 0;
                    if (s_stLog++ < 6)
                        std::printf("[GPU-CLEARPATH] rectangle with the stencil test on: DB_DEPTH_CONTROL %08x REFMASK %08x RENDER_CONTROL %08x -> %s\n",
                                    dbCtl, stRef, dbRenderCtrl, stencilFill >= 0 ? "stencil filled" : "stencil not touched (not modelled)");
                }
                // An ALWAYS depth write on a constant-Z rectangle clears any depth format (not only D32F),
                // including GX2ClearDepthStencilEx slow clears with CB_TARGET_MASK=0 and/or stencil ALWAYS.
                const uint32_t dbSize = regs_[0x28000u];
                const uint32_t dbPitch = ((dbSize & 0x3FFu) + 1u) * 8u;
                const uint32_t dbH = (dbPitch > 0) ? ((((dbSize >> 10) & 0xFFFFFu) + 1u) * 64u / dbPitch) : 0u;
                const uint32_t dbW = (dbPitch == 864u) ? 854u : dbPitch;
                const bool stencilAlwaysOk = !(dbCtl & 1u) || (((dbCtl >> 8) & 7u) == 7u);
                const bool constantDepth = dbBase && dbFmt != 0u &&
                    (dbCtl & 0x76u) == 0x76u && stencilAlwaysOk && // depth test + write, ALWAYS, stencil passes all
                    (regs_[0x8958u] & 0x3Fu) == 0x11u && vtxCnt == 4 && !fsStart &&
                    pos[6] == z && pos[10] == z && pos[14] == z;
                // The draw can stop at the logical edge of the last tile.
                // Check the quad itself, since the clear may use an unrestricted scissor.
                const auto covers = [&](uint32_t pitch, uint32_t h, bool macro) {
                    const float right = std::bit_cast<float>(pos[4]);
                    const float bottom = std::bit_cast<float>(pos[9]);
                    return std::bit_cast<float>(pos[0]) == 0 && std::bit_cast<float>(pos[1]) == 0 &&
                           pos[0] == pos[12] && pos[1] == pos[5] && pos[4] == pos[8] && pos[9] == pos[13] &&
                           right > float(pitch) - (macro ? 32 : 8) && right <= pitch &&
                           bottom > float(h) - (macro ? 16 : 8) && bottom <= h;
                };
                const bool dbMacro = ((regs_[0x28010u] >> 15) & 15u) >= 4u;
                const bool constantDepthD32 = constantDepth && dbFmt == 6u && dbSize != 0u &&
                    regs_[0x28004u] == 0 && !(dbCtl & 1u) && covers(dbPitch, dbH, dbMacro);
                bool gpuDone = false;
                uint32_t rectW = dstW, rectH = dstH;
                if (constantDepthD32 && !colorWriteEn && cb0Fmt == 0) {
                    // A full D32 fill can initialize storage subsequently bound as RGBA8.
                    // With colour disabled, CB_COLOR0_BASE and SIZE can still describe an unrelated surface.
                    const uint32_t bits = depthClearEn ? regs_[0x2802Cu] : z;
                    renderer_.GpuClearDepth(dbBase, dbW, dbH, dbPitch, cb0Fmt, std::bit_cast<float>(bits), dbBase, dbStencil);
                    pendingDepthFills_[dbBase] = {dbPitch, dbH, bits};
                    if (dbBase == cb0Base) useDepthFill(dbBase, dbPitch, dbH);
                    break;
                } else if (psUsesTex) {
                    // The texture covers the quad, excluding any final tile padding.
                    if (!fsStart && vtxCnt == 4 && covers(dstPitch, dstH, ((cb0Info >> 8) & 15u) >= 4u)) {
                        rectW = std::min(dstW, uint32_t(std::bit_cast<float>(pos[4])));
                        rectH = uint32_t(std::bit_cast<float>(pos[9]));
                    }
                    if (!pendingDepthFills_.empty() && (w1 >> 26) == 26u)
                        useDepthFill(texAddr, texPitch, texH);
                    if (texAddr != 0 && linearCbBases_.count(texAddr) != 0)
                        gpuDone = renderer_.GpuBlit(cb0Base, dstW, dstH, dstPitch, cb0Fmt, texAddr, texW, texH, false, rectW, rectH);
                } else {
                    const bool depthFill = depthClearEn || (constantDepth && dbSize != 0u && covers(dbPitch, dbH, dbMacro));
                    if (depthFill || stencilFill >= 0) {
                        float clearD = depthClearEn ? 1.0f : std::bit_cast<float>(z);
                        if (depthClearEn && regs_.count(0x2802Cu)) clearD = std::bit_cast<float>(regs_[0x2802Cu]);
                        const uint32_t clearW = (dbBase && dbSize) ? dbW : dstW;
                        const uint32_t clearH = (dbBase && dbSize) ? dbH : dstH;
                        const uint32_t clearPitch = (dbBase && dbSize) ? dbPitch : dstPitch;
                        // The plane that is not cleared keeps its contents.
                        gpuDone = renderer_.GpuClearDepth(cb0Base, clearW, clearH, clearPitch, cb0Fmt, clearD,
                                                          dbBase ? (dbBase | (regs_[0x28004u] & 0xFFu)) : 0u, // base | slice
                                                          dbStencil, stencilFill, depthFill);
                    }
                    if (colorWriteEn) {
                        float rgba[4];
                        for (int k = 0; k < 4; k++) std::memcpy(&rgba[k], &regs_[0x30000u + k * 4u], 4);
                        gpuDone = renderer_.GpuClear(cb0Base, dstW, dstH, dstPitch, cb0Fmt, ((cb0Info >> 12) & 7u) == 6u, rgba) || gpuDone;
                    } else {
                        // CB_TARGET_MASK == 0 (depth/stencil-only clear or depth expand pass):
                        // nothing reaches the color buffer, so leave the render target untouched.
                        break;
                    }
                }
                {
                    static const uint32_t s_watch = [](){ const char* e = debug::Value("gpu.dump.cb"); return e ? uint32_t(std::strtoul(e, nullptr, 16)) : 0u; }();
                    static uint32_t s_n = 0;
                    if (s_watch && cb0Base == s_watch && s_n++ < 60) {
                        float c[4]; for (int k = 0; k < 4; k++) std::memcpy(&c[k], &regs_[0x30000u + k * 4u], 4);
                        std::printf("[GPU-CLEARPATH] cb0=%08x %ux%u vtx=%u psTex=%d tex=%08x depthClr=%d mask=%x rgba=%g %g %g %g gpu=%d blend=%08x ctrl=%08x\n",
                                    cb0Base, dstW, dstH, vtxCnt, int(psUsesTex), texAddr, int(depthClearEn), cbTargetMask, c[0], c[1], c[2], c[3], int(gpuDone),
                                    regs_[0x28780u], cbCtrl);
                    }
                }
                linearCbBases_.insert(cb0Base);
                renderer_.NotifyColorBufferWritten(cb0Base, gpuDone ? 0u : dstPitch, dstH);
                if (gpuDone && colorWriteEn) trackWrite(cb0Base, cb0Info);
                if (!gpuDone) renderer_.InvalidateRenderTarget(cb0Base);
                if (gpuDone) {
                    // done on the GPU
                } else if (psUsesTex && texAddr != 0 && texW > 1 && texH > 1 && texW <= 8192 && texH <= 8192) {
                    renderer_.FlushRenderTarget(bus_, texAddr);
                    const uint8_t* srcPtr = bus_.GetPhysPtr(texAddr, texPitch * texH * 4u);
                    if (srcPtr) {
                        bool srcIsLinear = (texTileMode == 0 || texTileMode == 1 || linearCbBases_.count(texAddr) != 0);
                        for (uint32_t y = 0; y < rectH; y++) {
                            uint32_t sy = (y * texH) / rectH;
                            for (uint32_t x = 0; x < rectW; x++) {
                                uint32_t sx = (x * texW) / rectW;
                                uint32_t srcOff = 0;
                                if (srcIsLinear) {
                                    // Linear general / linear aligned / already-linear CB0 surface
                                    srcOff = (sy * texPitch + sx) * 4u;
                                } else {
                                    // R700 1D/2D micro-tiled (8x8 micro-tile)
                                    uint32_t microX = sx & 7u, microY = sy & 7u;
                                    uint32_t microIdx = (microY << 3) | microX;
                                    uint32_t tileX = sx >> 3, tileY = sy >> 3;
                                    uint32_t tilesPerRow = texPitch >> 3;
                                    srcOff = ((tileY * tilesPerRow + tileX) * 64u + microIdx) * 4u;
                                }
                                uint32_t dstOff = (y * dstPitch + x) * 4u;
                                dstPtr[dstOff + 0] = srcPtr[srcOff + 0];
                                dstPtr[dstOff + 1] = srcPtr[srcOff + 1];
                                dstPtr[dstOff + 2] = srcPtr[srcOff + 2];
                                dstPtr[dstOff + 3] = srcPtr[srcOff + 3];
                            }
                        }
                    }
                } else {
                    // Solid clear using PS ALU_CONST_0..3 (RGBA floats at 0x30000..0x3000C)
                    auto f2b = [](uint32_t bits) -> uint8_t {
                        float f = 0.0f; std::memcpy(&f, &bits, 4);
                        if (f < 0.0f) f = 0.0f;
                        if (f > 1.0f) f = 1.0f;
                        return uint8_t(f * 255.0f + 0.5f);
                    };
                    uint8_t r = f2b(regs_[0x30000u]);
                    uint8_t g = f2b(regs_[0x30004u]);
                    uint8_t b = f2b(regs_[0x30008u]);
                    uint8_t a = f2b(regs_[0x3000Cu]);
                    for (uint32_t y = 0; y < dstH; y++) {
                        uint8_t* row = dstPtr + y * dstPitch * 4u;
                        for (uint32_t x = 0; x < dstPitch; x++) {
                            row[x*4+0] = r; row[x*4+1] = g; row[x*4+2] = b; row[x*4+3] = a;
                        }
                    }
                }
            }
        }
        break;
    }
    case 0x72: // IT_STRMOUT_BASE_UPDATE: body[0] = buffer, body[1] = base address >> 8
        if (count >= 2) regs_[0x28AD8u + (body[0] & 3u) * 0x10u] = body[1];
        break;
    case 0x34: { // IT_STRMOUT_BUFFER_UPDATE: control, dst lo, dst hi, src lo / offset, src hi
        if (count < 5) break;
        const uint32_t buf = (body[0] >> 8) & 3u;
        auto bswap = [](uint32_t v) { return __builtin_bswap32(v); };
        // bit 0: store the filled size (dwords) to memory. The GPU reads and writes memory little-endian.
        if (body[0] & 1u) bus_.Write32(body[1] & ~3u, bswap(soOffsetDw_[buf]));
        switch ((body[0] >> 1) & 3u) { // where the buffer's write offset comes from
        case 0: soOffsetDw_[buf] = body[3]; break;                          // the packet
        case 1: break;                                                      // the current filled size
        case 2: soOffsetDw_[buf] = bswap(bus_.Read32(body[3] & ~3u)); break; // memory
        default: break;                                                     // unchanged
        }
        break;
    }
    case 0x39: // IT_MEM_SEMAPHORE: 64-bit little-endian semaphore signal (+1) / wait (-1) in RAM
        if (count >= 2) {
            renderer_.ResolveDeferredWrites(bus_);
            uint32_t addr = body[0] & ~7u;
            uint32_t sel = (body[1] >> 29) & 7u;
            if (addr != 0 && (sel == 6u || sel == 7u)) {
                uint64_t lo = __builtin_bswap32(bus_.Read32(addr));
                uint64_t hi = __builtin_bswap32(bus_.Read32(addr + 4u));
                uint64_t val = (hi << 32) | lo;
                if (sel == 6u) { // SEM_SEL_SIGNAL: increment 64-bit little-endian counter
                    val += 1u;
                } else if (val > 0) { // SEM_SEL_WAIT: decrement when non-zero
                    val -= 1u;
                }
                bus_.Write32(addr, __builtin_bswap32(uint32_t(val)));
                bus_.Write32(addr + 4u, __builtin_bswap32(uint32_t(val >> 32)));
                bus_.InvalidatePpcReservations(addr);
            }
        }
        break;
    case 0x3C: // IT_WAIT_REG_MEM: wait until a register or memory word has a value. Everything here
        break; // completes in order, so the condition already holds.
    case 0x3D: // IT_MEM_WRITE
        if (count >= 3) {
            renderer_.ResolveDeferredWrites(bus_); // the word can tell the CPU how far the GPU has come
            uint32_t swap = body[0] & 3u;
            uint32_t addr = body[0] & ~3u;
            uint32_t dataSel = (body[1] >> 29) & 7u;
            if (dataSel == 0) {
                bus_.Write32(addr, body[2]);
            } else if (dataSel == 1 && count >= 4) {
                if (swap == 3u) { // 64-bit swap: hi word first in big-endian RAM!
                    bus_.Write32(addr, body[3]);
                    bus_.Write32(addr + 4, body[2]);
                } else {
                    bus_.Write32(addr, body[2]);
                    bus_.Write32(addr + 4, body[3]);
                }
            }
        }
        break;
    case 0x2F: // IT_NUM_INSTANCES: instance count of the draws that follow
        if (count >= 1) numInstances_ = body[0] ? body[0] : 1u;
        break;
    case 0x47: // IT_EVENT_WRITE_EOP
        if (count >= 5) {
            // Publish pixels before the completion word or interrupt can
            // wake a CPU waiting to read the surface. Display scanout buffers stay GPU-resident
            // (ScanoutTexture / ReadRenderTargetRgba8 read them straight from Metal without CPU RAM).
            renderer_.ResolveDeferredWrites(bus_);
            bool kickedScanout = false;
            for (uint32_t base : pendingLinearWrites_) {
                if (scanoutBases_.count(base)) kickedScanout = true;
                else renderer_.FlushRenderTarget(bus_, base);
            }
            pendingLinearWrites_.clear();
            if (kickedScanout) renderer_.SubmitFrame();
            uint32_t swap = body[1] & 3u;
            uint32_t addrLo = body[1] & ~3u;
            uint32_t dataSel = (body[2] >> 29) & 7u;
            uint32_t intSel  = (body[2] >> 24) & 3u;
            if (addrLo != 0 && (dataSel == 1 || dataSel == 2)) {
                if (dataSel == 2 && swap == 3u) {
                    bus_.Write32(addrLo, body[4]);
                    bus_.Write32(addrLo + 4, body[3]);
                } else {
                    bus_.Write32(addrLo, body[3]);
                    if (dataSel == 2) bus_.Write32(addrLo + 4, body[4]);
                }
            }
            if (intSel != 0) {
                RaiseIhInterrupt(0xB5u, body[3]); // CP EOP (181)
            }
        }
        break;
    default: {
        if (itOp != 0x46u && itOp != 0x6Fu && itOp != 0x74u &&
            itOp != 0x28u && itOp != 0x23u && itOp != 0x2Fu) {
            static uint8_t s_unkPm4[256] = {}; // a few of each opcode
            if (s_unkPm4[itOp & 0xFFu] < 6 && ++s_unkPm4[itOp & 0xFFu]) {
                std::printf("[GPU-PM4-UNK] op=0x%02x cnt=%u b0=0x%08x b1=0x%08x b2=0x%08x b3=0x%08x b4=0x%08x\n",
                            itOp, count, count > 0 ? body[0] : 0, count > 1 ? body[1] : 0,
                            count > 2 ? body[2] : 0, count > 3 ? body[3] : 0, count > 4 ? body[4] : 0);
            }
        }
        break;
    }
    }
}

void LatteGpu::ProcessDmaRingBuffer() {
    if (dmaRbBase_ == 0) {
        dmaRbRptr_ = dmaRbWptr_;
        if (dmaRbRptrAddr_ != 0) bus_.Write32(dmaRbRptrAddr_ & ~3u, dmaRbRptr_);
        return;
    }
    // DMA_RB_CNTL bits 1..5: log2 of the ring size in dwords (the guest programs 0xB and wraps its
    // write pointer at 0x2000 bytes).
    uint32_t bufSzLog2 = (dmaRbCntl_ >> 1) & 0x1Fu;
    if (bufSzLog2 > 20u) bufSzLog2 = 12u;
    uint32_t byteMask = (1u << (bufSzLog2 + 2u)) - 1u;
    uint32_t basePhys = dmaRbBase_ << 8;

    auto readDword = [&]() -> uint32_t {
        uint32_t v = bus_.Read32(basePhys + (dmaRbRptr_ & byteMask));
        dmaRbRptr_ = (dmaRbRptr_ + 4u) & byteMask;
        return v;
    };

    static uint32_t s_dmaLog = 0;
    uint64_t dmaBytes = 0;
    const auto dma0 = std::chrono::steady_clock::now();
    uint32_t safety = 0;
    while ((dmaRbRptr_ & byteMask) != (dmaRbWptr_ & byteMask) && safety++ < 16384u) {
        uint32_t hdr = readDword();
        uint32_t cmd = hdr >> 28;
        if (s_dmaLog++ < 25) {
            std::printf("[GPU-DMA-PKT] hdr=0x%08x cmd=0x%x rptr=0x%x wptr=0x%x\n", hdr, cmd, dmaRbRptr_, dmaRbWptr_);
        }
        switch (cmd) {
        case 0xF: // DMA_PACKET_NOP
            break;
        case 0x1: { // DMA_PACKET_WRITE
            uint32_t count = hdr & 0xFFFFu;
            uint32_t dst = readDword();
            for (uint32_t i = 0; i < count; i++) {
                uint32_t v = readDword();
                bus_.Write32(dst + i * 4u, v);
            }
            break;
        }
        case 0x3: { // DMA_PACKET_COPY (R700: 5 dwords: hdr, dstLo, srcLo, dstHi, srcHi)
            uint32_t count = hdr & 0xFFFFFu;
            uint32_t dst = readDword();
            uint32_t src = readDword();
            (void)readDword(); // dstHi
            (void)readDword(); // srcHi
            // Plain memory on both sides and no overlap: one block move gives the same bytes as the
            // loop. Everything else (registers, a range crossing a region, overlap) keeps the loop.
            const uint64_t bytes = (hdr & (1u << 20)) ? uint64_t(count) : uint64_t(count) * 4u;
            const bool apart = uint64_t(dst) + bytes <= src || uint64_t(src) + bytes <= dst;
            uint8_t* d = (count && apart && (dst & 3u) == 0 && (src & 3u) == 0) ? bus_.GetPhysPtr(dst, uint32_t(bytes)) : nullptr;
            uint8_t* sp = d ? bus_.GetPhysPtr(src, uint32_t(bytes)) : nullptr;
            if (d && sp) {
                std::memcpy(d, sp, size_t(bytes));
            } else if (hdr & (1u << 20)) { // byte copy
                for (uint32_t i = 0; i < count; i++) bus_.Write8(dst + i, bus_.Read8(src + i));
            } else {
                for (uint32_t i = 0; i < count; i++) bus_.Write32(dst + i * 4u, bus_.Read32(src + i * 4u));
            }
            dmaBytes += bytes;
            break;
        }
        case 0x6: { // DMA_PACKET_FENCE (R700: 4 dwords: hdr, addrLo, addrHi, data)
            uint32_t addr = readDword();
            (void)readDword(); // addrHi
            uint32_t data = readDword();
            if (addr != 0) bus_.Write32(addr & ~3u, data);
            break;
        }
        case 0x7: // DMA_PACKET_TRAP -> raises R700 IH src_id=0xE0 (224 = DMA_TRAP)
            RaiseIhInterrupt(0xE0u, 0u);
            break;
        case 0xD: { // DMA_PACKET_CONSTANT_FILL (R700: 4 dwords: hdr, dstLo, data, dstHi)
            uint32_t count = hdr & 0xFFFFFu;
            uint32_t dst = readDword();
            uint32_t data = readDword();
            (void)readDword(); // dstHi
            if (uint8_t* d = (count && (dst & 3u) == 0) ? bus_.GetPhysPtr(dst, count * 4u) : nullptr) {
                const uint32_t be = __builtin_bswap32(data); // guest memory is big-endian
                // (Handing the pages back to the host for fresh zero pages instead was tried for large
                // clears: slower. The remap costs more than the write, and the cores then take the page
                // faults.)
                const size_t bytes = size_t(count) * 4u;
                if (be == 0u || (be & 0xFFu) * 0x01010101u == be) std::memset(d, int(be & 0xFFu), bytes);
                else host::FillPattern4(d, &be, size_t(count) * 4u);
            } else {
                for (uint32_t i = 0; i < count; i++) bus_.Write32(dst + i * 4u, data);
            }
            dmaBytes += uint64_t(count) * 4u;
            break;
        }
        default:
            // Advance to wptr on unknown packet to avoid desync
            dmaRbRptr_ = dmaRbWptr_ & byteMask;
            break;
        }
    }
    if (dmaRbRptrAddr_ != 0) {
        bus_.Write32(dmaRbRptrAddr_ & ~3u, dmaRbRptr_);
    }
    static const bool s_hitch = debug::Value("hitch") != nullptr;
    if (s_hitch) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - dma0).count();
        if (ms > 2.0) std::printf("[HITCH] GPU DMA engine: %.1f MiB moved or filled in %.1f ms inside one register write\n", double(dmaBytes) / 1048576.0, ms);
    }
}

void LatteGpu::RaiseIhInterrupt(uint8_t srcId, uint32_t srcData) {
    if (!(ihRbCntl_ & 1u) || !(ihCntl_ & 1u) || ihRbBase_ == 0) return;
    if (!building_) renderer_.ResolveDeferredWrites(bus_); // (a build only starts with nothing owed)
    uint32_t szLog2 = (ihRbCntl_ >> 1) & 0x1Fu;
    if (szLog2 < 2 || szLog2 > 18) szLog2 = 10;
    uint32_t byteMask = (1u << (szLog2 + 2u)) - 1u;
    uint32_t basePhys = ihRbBase_ << 8;
    uint32_t entryAddr = basePhys + (ihRbWptr_ & byteMask);
    // R700 16-byte IV entry (4 dwords)
    bus_.Write32(entryAddr + 0x0, uint32_t(srcId));
    bus_.Write32(entryAddr + 0x4, srcData);
    bus_.Write32(entryAddr + 0x8, 0u);
    bus_.Write32(entryAddr + 0xC, 0u);
    ihRbWptr_ = (ihRbWptr_ + 16u) & byteMask;
    if (ihRbWptrAddrLo_ != 0) {
        bus_.Write32(ihRbWptrAddrLo_ & ~3u, ihRbWptr_);
    }
    if (irqCb_) {
        if (onWorker_) irqPending_.store(true, std::memory_order_release); // delivered by the CPU thread
        else irqCb_();
    }
}

void LatteGpu::EmitVsync() {
    Guard g(*this);
    vsyncCount_++;
    vsyncHostUs_ = (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!(ihRbCntl_ & 1u) || !(ihCntl_ & 1u)) return;
    RaiseIhInterrupt(0x01u, 0u); // D1 VBLANK (TV)
    RaiseIhInterrupt(0x02u, 3u); // D1 VLINE/VSYNC (TV -> avm/TVEVsyncSignal)
    RaiseIhInterrupt(0x05u, 0u); // D2 VBLANK (GamePad DRC)
    RaiseIhInterrupt(0x06u, 3u); // D2 VLINE/VSYNC (GamePad DRC -> avm)
}

void LatteGpu::LatchOverlay(unsigned pipeIdx) {
    const uint32_t base = pipeIdx ? 0x6800u : 0x6000u;
    auto get = [&](uint32_t r, uint32_t def = 0u) {
        auto it = regs_.find(r);
        return it != regs_.end() ? it->second : def;
    };
    OvlLatch& o = ovlLatch_[pipeIdx & 1u];
    o.enabled = (get(base + 0x180u) & 1u) != 0;
    o.control = get(base + 0x184u);
    o.addr = get(base + 0x190u) & ~0xFFu;
    o.pitch = get(base + 0x198u) & 0x3FFFu;
    o.start = get(base + 0x1A4u);
    o.end = get(base + 0x1A8u);
    o.grphAlpha = uint8_t(get(base + 0x304u, 0xFFu) & 0xFFu);
    o.ovlAlpha = uint8_t(get(base + 0x308u, 0x00u) & 0xFFu);
    o.alphaControl = get(base + 0x30Cu, 0x02u);
}

LatteGpu::DisplaySurface LatteGpu::GetPipeSurface(uint32_t base, unsigned pipeIdx) const {
    Guard g(*this);
    auto get = [&](uint32_t r, uint32_t def = 0u) {
        auto it = regs_.find(r);
        return it != regs_.end() ? it->second : def;
    };
    // D*CRTC_CONTROL bit 0 = CRTC_MASTER_EN (treat unwritten as active for early/test scanout)
    const bool crtcOn = (get(base + 0x080u, 1u) & 1u) != 0;
    // D*CRTC_BLANK_CONTROL: bit 8 = BLANK_DATA_EN (AMD RV770), bit 0 = blank double-buffer
    const bool blanked = (get(base + 0x084u) & 0x0101u) != 0;
    const OvlLatch& o = ovlLatch_[pipeIdx & 1u];
    const uint32_t sx = (o.start >> 16) & 0x3FFFu;
    const uint32_t sy = o.start & 0x3FFFu;
    const uint32_t ex = (o.end >> 16) & 0x3FFFu;
    const uint32_t ey = o.end & 0x3FFFu;
    DisplaySurface s;
    s.enabled = crtcOn && !blanked && (get(base + 0x100u) & 1u) != 0;
    s.control = get(base + 0x104u);
    s.primaryAddr = get(base + 0x110u) & ~0xFFu;
    s.secondaryAddr = get(base + 0x118u) & ~0xFFu;
    s.pitch = get(base + 0x120u);
    const uint32_t gx0 = get(base + 0x12Cu), gy0 = get(base + 0x130u);
    const uint32_t gx1 = get(base + 0x134u), gy1 = get(base + 0x138u);
    s.width = (gx1 > gx0) ? (gx1 - gx0) : 0u;
    s.height = (gy1 > gy0) ? (gy1 - gy0) : 0u;
    s.ovlEnabled = crtcOn && !blanked && o.enabled;
    s.ovlControl = o.control;
    s.ovlAddr = o.addr;
    s.ovlPitch = o.pitch;
    s.ovlStartX = sx;
    s.ovlStartY = sy;
    s.ovlWidth = (ex > sx) ? (ex - sx) : 0u;
    s.ovlHeight = (ey > sy) ? (ey - sy) : 0u;
    s.grphAlpha = o.grphAlpha;
    s.ovlAlpha = o.ovlAlpha;
    s.alphaControl = o.alphaControl;
    return s;
}

LatteGpu::DisplaySurface LatteGpu::GetTvSurface() const {
    return GetPipeSurface(0x6000u, 0u);
}

LatteGpu::DisplaySurface LatteGpu::GetDrcSurface() const {
    return GetPipeSurface(0x6800u, 1u);
}

} // namespace console
