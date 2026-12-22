#pragma once
#include "console/latte/gpu/reg_file.h"
#include <cstdint>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "host/gpu/renderer.h"
#include "console/latte/gpu/uvd.h"

namespace console {
class Bus;

// Latte GPU (AMD Radeon R700 / Evergreen) MMIO & PM4 Command Processor
// Mapped at physical 0x0C200000..0x0C27FFFF (512 KiB register aperture)
class LatteGpu {
public:
    explicit LatteGpu(Bus& bus);
    ~LatteGpu();

    // Register access from the emulated CPUs. Command processing itself runs on the GPU thread
    // (as on hardware, the GPU consumes its ring asynchronously); gpu.sync keeps it inline.
    uint32_t Read32(uint32_t offset) { Guard g(*this); return ReadReg(offset); }
    void     Write32(uint32_t offset, uint32_t val) { Guard g(*this); WriteReg(offset, val); }
    // True once after the GPU thread raised an interrupt: the caller (CPU thread) delivers it.
    uint64_t CpuWaitNanos() const { return guardWaitNs_; }
    // Host time the GPU thread spent processing commands (not waiting for work).
    uint64_t WorkerBusyNanos() const { return workerBusyNs_.load(std::memory_order_relaxed); }
    uint64_t tvFlips_ = 0;
    bool TakeWorkerIrq() { return irqPending_.load(std::memory_order_relaxed) && irqPending_.exchange(false); }

    // Emit an R700 Interrupt Handler (IH) ring buffer entry & fire GPU IRQ
    void SetIrqCallback(std::function<void()> cb) { irqCb_ = std::move(cb); }
    void EmitVsync();
    uint64_t DisplayRefreshes() const { return vsyncCount_.load(std::memory_order_relaxed); }

    struct DisplaySurface {
        bool     enabled = false;
        uint32_t control = 0;
        uint32_t primaryAddr = 0;
        uint32_t secondaryAddr = 0;
        uint32_t pitch = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        // Hardware overlay plane (D*OVL, +0x180..+0x1AC) and alpha blender (+0x304..+0x30C)
        bool     ovlEnabled = false;
        uint32_t ovlControl = 0;
        uint32_t ovlAddr = 0;
        uint32_t ovlPitch = 0;
        uint32_t ovlStartX = 0;
        uint32_t ovlStartY = 0;
        uint32_t ovlWidth = 0;
        uint32_t ovlHeight = 0;
        uint8_t  grphAlpha = 0xFF;     // D*GRPH_ALPHA [7:0] (reset value 0xFF)
        uint8_t  ovlAlpha = 0x00;      // D*OVL_ALPHA [7:0] (reset value 0x00)
        uint32_t alphaControl = 0x02;  // D*OVL_ALPHA_CONTROL (mode [1:0], premult [8], inv [16])
    };

    DisplaySurface GetTvSurface() const;
    DisplaySurface GetDrcSurface() const;
    // Read back a GPU-resident render target into guest RAM so CPU-side scanout sees it.
    void FlushScanout(uint32_t addr) { if (addr) { RenderGuard g(*this); renderer_.FlushRenderTarget(bus_, addr); } }
    // Direct RGBA8 readback of a GPU-resident scanout target into `out` (w*h*4) without writing back to guest RAM.
    // allowAsync (the DRH's capture at vsync): while the GPU thread builds a shader the answer is the picture read
    // last for this address, as a real scan-out does not wait for the chip either; the caller (the machine thread) is
    // not held up for the length of the build.
    bool ReadScanoutRgba8(uint32_t addr, uint32_t w, uint32_t h, std::vector<uint8_t>& out, bool allowAsync = false) {
        if (!addr) return false;
        if (allowAsync) {
            Guard g(*this);
            if (building_ && lastRgba_.addr == addr && lastRgba_.w == w && lastRgba_.h == h && !lastRgba_.px.empty()) {
                out = lastRgba_.px;
                return true;
            }
        }
        RenderGuard g(*this);
        const bool ok = renderer_.ReadRenderTargetRgba8(addr, w, h, out, allowAsync);
        if (ok && allowAsync) {
            lastRgba_.addr = addr; lastRgba_.w = w; lastRgba_.h = h;
            lastRgba_.px.assign(out.begin(), out.end());
        }
        return ok;
    }
    // While the GPU thread builds a shader the answer is the one given last for this address (the
    // picture on screen stays), so the caller is not held up for the length of the build.
    void* ScanoutTexture(uint32_t addr) {
        if (!addr) return nullptr;
        {
            Guard g(*this);
            if (building_) {
                for (auto& e : lastScan_) if (e.addr == addr) return e.tex;
            } else {
                return RememberScan(addr, renderer_.ScanoutTexture(addr));
            }
        }
        RenderGuard g(*this);
        return RememberScan(addr, renderer_.ScanoutTexture(addr));
    }

private:
    // Taken by the CPU threads around every access; the GPU thread holds it while it works and
    // hands it over between packets whenever a CPU thread is waiting.
    struct Guard {
        const LatteGpu& g;
        explicit Guard(const LatteGpu& gpu) : g(gpu) {
            if (g.mu_.try_lock()) return;
            g.waiters_.fetch_add(1, std::memory_order_acq_rel);
            auto t0 = std::chrono::steady_clock::now();
            g.mu_.lock();
            g.waiters_.fetch_sub(1, std::memory_order_acq_rel);
            g.guardWaitNs_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        }
        ~Guard() { g.mu_.unlock(); }
    };
    // For the CPU-side calls that use the renderer: also waits out a shader build on the GPU thread,
    // which leaves the registers open (see building_) but not the renderer.
    struct RenderGuard {
        const LatteGpu& g;
        explicit RenderGuard(const LatteGpu& gpu) : g(gpu) {
            for (;;) {
                g.mu_.lock();
                if (!g.building_) return;
                g.mu_.unlock();
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        ~RenderGuard() { g.mu_.unlock(); }
    };
    struct ScanEntry { uint32_t addr = 0; void* tex = nullptr; };
    ScanEntry lastScan_[2];
    struct { uint32_t addr = 0, w = 0, h = 0; std::vector<uint8_t> px; } lastRgba_; // see ReadScanoutRgba8
    unsigned lastScanNext_ = 0;
    void* RememberScan(uint32_t addr, void* tex) {
        for (auto& e : lastScan_) if (e.addr == addr) { e.tex = tex; return tex; }
        lastScan_[lastScanNext_++ & 1u] = {addr, tex};
        return tex;
    }
    DisplaySurface GetPipeSurface(uint32_t base, unsigned pipeIdx) const;
    struct OvlLatch {
        bool     enabled = false;
        uint32_t control = 0;
        uint32_t addr = 0;
        uint32_t pitch = 0;
        uint32_t start = 0;
        uint32_t end = 0;
        uint8_t  grphAlpha = 0xFF;
        uint8_t  ovlAlpha = 0x00;
        uint32_t alphaControl = 0x02;
    };
    OvlLatch ovlLatch_[2]{};
    void LatchOverlay(unsigned pipeIdx);
    uint32_t ReadReg(uint32_t offset);
    void     WriteReg(uint32_t offset, uint32_t val);
    void RaiseIhInterrupt(uint8_t srcId, uint32_t srcData = 0);
    void WorkerMain();
    void YieldToCpu() {
        if (__builtin_expect(onWorker_ && waiters_.load(std::memory_order_relaxed) > 0, 0)) {
            renderer_.ResolveDeferredWrites(bus_); // the CPU is about to see the registers as they are now
            mu_.unlock();
            while (waiters_.load(std::memory_order_acquire) > 0) std::this_thread::yield();
            mu_.lock();
        }
    }
    mutable std::mutex mu_;
    mutable std::atomic<int> waiters_{0};
    std::atomic<uint64_t> workerBusyNs_{0};
    std::atomic<uint64_t> vsyncCount_{0};
    long long vsyncHostUs_ = 0;    // host time of the last one
    mutable uint64_t guardWaitNs_ = 0; // host time CPU threads spent waiting for the GPU thread (written under mu_)
    std::mutex kickMu_;
    std::condition_variable kickCv_;
    bool kick_ = false, quit_ = false;
    // The GPU thread is building a shader or pipeline for the host and has let go of mu_ for it: the
    // registers can be used, the renderer cannot. Written by the GPU thread with mu_ held.
    bool building_ = false;
    bool onWorker_ = false;   // the GPU thread is inside ProcessRingBuffer (only it reads this)
    bool threaded_ = true;
    std::thread worker_;
    std::atomic<bool> irqPending_{false};
    std::atomic<bool> flipPending_{false};

    void ProcessRingBuffer();
    void ProcessIndirectBuffer(uint32_t basePhys, uint32_t dwords);
    void ProcessPm4Packet(uint32_t hdr, const uint32_t* body, uint32_t count);
    void ProcessDmaRingBuffer();

    Bus& bus_;
    console::RegFile regs_;
    // Flat mirror of the ALU constant registers (0x30000..0x31FFF: 256 PS vec4s, then 256 VS vec4s),
    // which every draw uploads whole.
    uint32_t aluConst_[2048]{};
    void SetAluReg(uint32_t off, uint32_t v) {
        regs_[off] = v;
        if (off - 0x30000u < 0x2000u) aluConst_[(off - 0x30000u) >> 2] = v;
    }

    // Microcode RAMs (auto-incrementing address/data ports)
    std::vector<uint32_t> rlcUcode_;
    uint32_t rlcUcodeAddr_ = 0;

    std::vector<uint32_t> pfpUcode_;
    uint32_t pfpUcodeAddr_ = 0;

    std::vector<uint32_t> meUcode_;
    uint32_t meUcodeRAddr_ = 0;
    uint32_t meUcodeWAddr_ = 0;

    // CP Ring Buffer state
    uint32_t cpRbBase_ = 0;      // 256-byte aligned physical base
    uint32_t cpRbCntl_ = 0;      // bufSize = 1 << ((cntl & 0x3F) + 1) dwords
    uint32_t cpRbRptr_ = 0;
    uint32_t cpRbWptr_ = 0;
    uint32_t cpRbRptrAddr_ = 0;  // physical address where GPU writes RPTR

    // R700 DMA Ring Buffer state (0xD000..0xD02C)
    uint32_t dmaRbCntl_ = 0;
    uint32_t dmaRbBase_ = 0;
    uint32_t dmaRbRptr_ = 0;
    uint32_t dmaRbWptr_ = 0;
    uint32_t dmaRbRptrAddr_ = 0;

    // R700 Interrupt Handler (IH) Ring Buffer (0x3E00..0x3E18)
    uint32_t ihRbCntl_ = 0;
    uint32_t ihRbBase_ = 0;
    uint32_t ihRbRptr_ = 0;
    uint32_t ihRbWptr_ = 0;
    uint32_t ihRbWptrAddrLo_ = 0;
    uint32_t ihCntl_ = 0;
    uint32_t indexType_ = 0;
    uint32_t indexSwap_ = 0;
    uint32_t ctlConst_[2] = {};
    uint32_t numInstances_ = 1; // IT_NUM_INSTANCES
    uint32_t soOffsetDw_[4] = {}; // stream-out: write position in each buffer, in dwords
    std::unordered_set<uint32_t> linearCbBases_;
    std::unordered_set<uint32_t> pendingLinearWrites_;
    struct DepthFill { uint32_t pitch, height, bits; };
    std::unordered_map<uint32_t, DepthFill> pendingDepthFills_;
    // Active TV/DRC display scanout surfaces (D1/D2 primary, secondary, overlay): displayed directly
    // from their GPU Metal textures via ScanoutTexture / ReadRenderTargetRgba8, so EOP fences do not
    // stall the GPU thread to mirror them back to guest RAM.
    std::unordered_set<uint32_t> scanoutBases_;
    std::function<void()> irqCb_;
    host::Renderer renderer_;
    Uvd uvd_;
};

} // namespace console
