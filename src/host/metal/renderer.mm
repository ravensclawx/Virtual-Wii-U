#include "debug/debug.h"
#include "host/metal/renderer_impl.h"

namespace host {

// Scaled copy between textures (Metal's blit encoder cannot scale or convert formats).
static NSString* const kBlitShader = @R"(
#include <metal_stdlib>
using namespace metal;
struct BlitV { float4 pos [[position]]; float2 uv; };
vertex BlitV blit_v(uint vid [[vertex_id]]) {
    BlitV o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.uv = p;
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    return o;
}
fragment float4 blit_f(BlitV in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
                       constant float2& scale [[buffer(0)]]) {
    return t.sample(s, in.uv * scale);
}
struct DepthOut { float depth [[depth(any)]]; };
fragment float4 fill_f(BlitV in [[stage_in]], texture2d<float> t [[texture(0)]]) { return t.read(uint2(in.pos.xy)); }
fragment DepthOut fill_d(BlitV in [[stage_in]], depth2d<float> t [[texture(0)]]) { return { t.read(uint2(in.pos.xy)) }; }
)";

bool MetalRenderer::Impl::AllocRingSet(RingSet& r) {
    r.uboVs = [dev newBufferWithLength:kUboRing options:MTLResourceStorageModeShared];
    r.uboPs = [dev newBufferWithLength:kUboRing options:MTLResourceStorageModeShared];
    r.vbo   = [dev newBufferWithLength:kVboRing options:MTLResourceStorageModeShared];
    r.ibo   = [dev newBufferWithLength:kIboRing options:MTLResourceStorageModeShared];
    return r.uboVs && r.uboPs && r.vbo && r.ibo;
}

void MetalRenderer::Impl::FlushStaging() {
    static const bool s_sync = debug::Value("gpu.sync.flush") != nullptr;
    if (s_sync) { Flush(6); return; }
    if (Submit()) o.flushReasons_[6]++;
    // Scanout may already have submitted this set. Only skip rotation if
    // nothing is in flight and there is no staging space to reclaim.
    if (!ringSets[ringCur].last && !batchDraws) return;
    const uint32_t next = (ringCur + 1u) % kRingSets;
    RingSet& r = ringSets[next];
    if (!r.vbo && !AllocRingSet(r)) { // no memory for another set: fall back to waiting
        r = RingSet{};
        if (ringSets[ringCur].last) { [ringSets[ringCur].last waitUntilCompleted]; ringSets[ringCur].last = nil; }
    } else {
        if (r.last) {
            CFTimeInterval w0 = CACurrentMediaTime();
            [r.last waitUntilCompleted];
            { const double w = CACurrentMediaTime() - w0; stWaitSecs += w; o.gpuWaitSecs_ += w; }
            stWaits++;
            r.last = nil;
        }
        ringCur = next;
        uboVs = r.uboVs; uboPs = r.uboPs; vbo = r.vbo; ibo = r.ibo;
    }
    uboOff = vboOff = iboOff = 0;
    batchDraws = 0;
}

id<MTLCommandBuffer> MetalRenderer::Impl::Batch() {
    if (!batch) batch = [queue commandBuffer];
    return batch;
}

void MetalRenderer::Impl::EndEncoder() {
    if (enc) {
        [enc endEncoding]; enc = nil; encRt = nullptr; encDepth = nil;
        if (profOn && batch) {
            std::string key = profKey;
            uint64_t nd = profDraws;
            profDraws = 0;
            [batch commit];
            [batch waitUntilCompleted]; // serial, so the times of different passes cannot overlap
            {
                std::lock_guard<std::mutex> lk(profMu);
                ProfEntry& pe = prof[key];
                pe.secs += batch.GPUEndTime - batch.GPUStartTime;
                pe.passes++;
                pe.draws += nd;
            }
            batch = nil;
        }
    }
}

void MetalRenderer::Impl::ProfReport() {
    std::vector<std::pair<double, std::string>> v;
    double total = 0;
    {
        std::lock_guard<std::mutex> lk(profMu);
        for (auto& [k, pe] : prof) {
            char line[200];
            std::snprintf(line, sizeof line, "%7.1f ms  %5llu passes %5llu draws  %s", pe.secs * 1e3,
                          (unsigned long long)pe.passes, (unsigned long long)pe.draws, k.c_str());
            v.push_back({pe.secs, line});
            total += pe.secs;
        }
        prof.clear();
    }
    std::sort(v.rbegin(), v.rend());
    std::printf("[GPU-PROF] total GPU %.0f ms over the last 5000 draws\n", total * 1e3);
    for (size_t i = 0; i < v.size() && i < 14; i++) std::printf("[GPU-PROF] %s\n", v[i].second.c_str());
}

void MetalRenderer::Impl::Flush(int reason) {
    EndEncoder();
    if (batch) {
        o.flushReasons_[reason & 7]++;
        [batch commit];
        CFTimeInterval w0 = CACurrentMediaTime();
        [batch waitUntilCompleted];
        { const double w = CACurrentMediaTime() - w0; stWaitSecs += w; o.gpuWaitSecs_ += w; }
        stGpuSecs += batch.GPUEndTime - batch.GPUStartTime;
        stKernSecs += batch.kernelEndTime - batch.kernelStartTime;
        stWaits++;
        batch = nil;
        lastCommitted = nil;
        for (auto& r : ringSets) r.last = nil; // the queue is serial: everything submitted earlier has finished too
    } else {
        // Nothing open, but a staging set submitted without waiting may still be running.
        for (auto& r : ringSets) if (r.last) { [r.last waitUntilCompleted]; r.last = nil; }
    }
    uboOff = vboOff = iboOff = 0;
    batchDraws = 0;
}

bool MetalRenderer::Impl::Init() {
    dev = MTLCreateSystemDefaultDevice();
    if (!dev) return false;
    queue = [dev newCommandQueue];
    if (!queue) return false;
    float32Filter = dev.supports32BitFloatFiltering;

    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = sd.tAddressMode = sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    linearSampler = [dev newSamplerStateWithDescriptor:sd];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    nearestSampler = [dev newSamplerStateWithDescriptor:sd];

    AllocRingSet(ringSets[0]);
    uboVs = ringSets[0].uboVs; uboPs = ringSets[0].uboPs; vbo = ringSets[0].vbo; ibo = ringSets[0].ibo;
    if (!linearSampler || !nearestSampler || !uboVs || !uboPs || !vbo || !ibo) return false;

    NSError* err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kBlitShader options:nil error:&err];
    if (!lib) {
        std::fprintf(stderr, "[MTL3D] blit shader: %s\n", err.localizedDescription.UTF8String);
        return false;
    }
    blitLib = lib;
    for (uint32_t k : {0u, 1u, 4u}) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"blit_v"];
        pd.fragmentFunction = [lib newFunctionWithName:@"blit_f"];
        pd.colorAttachments[0].pixelFormat = RtPixelFormat(k);
        blitPipe[k] = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!blitPipe[k]) {
            std::fprintf(stderr, "[MTL3D] blit pipeline: %s\n", err.localizedDescription.UTF8String);
            return false;
        }
    }

    // 1x1 white dummy texture for unused slots
    dummyTex.tex = MakeTexture(MTLPixelFormatRGBA8Unorm, 1, 1, MTLTextureUsageShaderRead);
    if (!dummyTex.tex) return false;
    dummyTex.width = dummyTex.height = 1;
    const uint32_t white = 0xFFFFFFFFu;
    [dummyTex.tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&white bytesPerRow:4];
    {
        MTLTextureDescriptor* cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:1 mipmapped:NO];
        cd.usage = MTLTextureUsageShaderRead;
        dummyCube = [dev newTextureWithDescriptor:cd];
        if (!dummyCube) return false;
        dummyArr = MakeArrayTexture(MTLPixelFormatRGBA8Unorm, 1, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeShared);
        if (!dummyArr) return false;
        [dummyArr replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:0 withBytes:&white bytesPerRow:4 bytesPerImage:4];
        for (uint32_t f = 0; f < 6u; f++)
            [dummyCube replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:f withBytes:&white bytesPerRow:4 bytesPerImage:4];
        MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        sd.sAddressMode = sd.tAddressMode = sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
        atlasSampler = [dev newSamplerStateWithDescriptor:sd];
        if (!atlasSampler) return false;
    }

    std::printf("[MTL3D] Initialized Latte R700 Metal 3D pipeline on %s\n", dev.name.UTF8String);
    return true;
}

bool MetalRenderer::Impl::Submit() {
    EndEncoder();
    if (!batch) return false;
    [batch commit];
    ringSets[ringCur].last = batch;
    lastCommitted = batch;
    batch = nil;
    return true;
}

id<MTLTexture> MetalRenderer::Impl::ScanoutTexture(uint32_t cb0Base) {
    RenderTarget* latest = LatestRt(cb0Base);
    if (!latest || !latest->resident || !latest->dirtyGpu || latest->sliced || !latest->color) return nil;
    Submit();
    return latest->color;
}

// ---- public interface: every entry point drains its own autorelease pool ---------------------

MetalRenderer::MetalRenderer() = default;

MetalRenderer::~MetalRenderer() {
    @autoreleasepool {
        if (impl_) impl_->Flush(0);
        delete impl_;
        impl_ = nullptr;
    }
}

bool MetalRenderer::Init() {
    if (ready_ || initFailed_) return ready_;
    @autoreleasepool {
        if (!impl_) impl_ = new Impl(*this);
        ready_ = impl_->Init();
        if (!ready_) {
            initFailed_ = true; // do not retry on every draw
            std::fprintf(stderr, "[MTL3D] Metal initialisation failed\n");
        }
    }
    return ready_;
}

void MetalRenderer::SubmitFrame() {
    if (!ready_) return;
    impl_->frameEpoch++;
    @autoreleasepool { impl_->FlushStaging(); }
}

void MetalRenderer::FlushBatch(int reason) {
    if (!ready_) return;
    @autoreleasepool { impl_->Flush(reason); }
}

bool MetalRenderer::ExecuteDraw(console::Bus& bus, const R700DrawState& state) {
    if (!ready_ && !Init()) return false;
    @autoreleasepool { return impl_->ExecuteDraw(bus, state); }
}

void* MetalRenderer::ScanoutTexture(uint32_t cb0Base) {
    if (!ready_ || cb0Base == 0) return nullptr;
    @autoreleasepool { return (__bridge void*)impl_->ScanoutTexture(cb0Base); }
}

void MetalRenderer::ResolveDeferredWrites(console::Bus& bus) {
    if (!impl_ || impl_->intWrites.empty()) return;
    @autoreleasepool { impl_->ResolveIntWrites(bus); }
}

void MetalRenderer::FlushRenderTarget(console::Bus& bus, uint32_t cb0Base) {
    if (!ready_ || cb0Base == 0) return;
    @autoreleasepool { impl_->FlushRenderTarget(bus, cb0Base); }
}

bool MetalRenderer::ReadRenderTargetRgba8(uint32_t cb0Base, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    if (!ready_ || cb0Base == 0 || w == 0 || h == 0) return false;
    @autoreleasepool { return impl_->ReadRenderTargetRgba8(cb0Base, w, h, out); }
}

bool MetalRenderer::GpuClear(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, bool srgb, const float rgba[4]) {
    if (!ready_ && !Init()) return false;
    @autoreleasepool { return impl_->GpuClear(cb0Base, width, height, pitch, cb0Format, srgb, rgba); }
}

bool MetalRenderer::GpuClearDepth(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, float depth, uint32_t dbBase,
                                  bool dbStencil, int stencil, bool clearDepth) {
    if (!ready_ && !Init()) return false;
    @autoreleasepool { return impl_->GpuClearDepth(cb0Base, width, height, pitch, cb0Format, depth, dbBase, dbStencil, stencil, clearDepth); }
}

bool MetalRenderer::GpuBlit(uint32_t dstBase, uint32_t dstW, uint32_t dstH, uint32_t dstPitch, uint32_t dstFormat,
                            uint32_t srcBase, uint32_t srcW, uint32_t srcH, bool resolve) {
    if (!ready_) return false;
    @autoreleasepool { return impl_->GpuBlit(dstBase, dstW, dstH, dstPitch, dstFormat, srcBase, srcW, srcH, resolve); }
}

void MetalRenderer::InvalidateRenderTarget(uint32_t cb0Base) {
    if (!ready_) return;
    for (auto& [k, rt] : impl_->rtCache) {
        if (rt.cb0Base == cb0Base) { rt.resident = false; rt.dirtyGpu = false; }
    }
}

void MetalRenderer::SyncTextureCache(uint32_t base, uint64_t bytes) {
    if (!ready_ || !bytes) return;
    // Force the next sample of each upload in range to check guest memory.
    // Unchanged bytes can keep their Metal texture. A new upload at the same
    // address must be visible even when the previous draw just sampled it.
    auto& uploads = impl_->uploads;
    for (auto it = uploads.lower_bound(base); it != uploads.end() && it->first < base + bytes; ++it)
        for (auto& [view, texture] : it->second)
            texture.lastHashDraw = drawsExecuted_ - 256u, texture.lastHashFrame = ~0ull;
}

void MetalRenderer::NotifyColorBufferWritten(uint32_t cb0Base, uint32_t ramPitch, uint32_t ramHeight) {
    if (!cb0Base) return;
    if (ramPitch) ramSurfaces_[cb0Base] = {ramPitch, ramHeight};
    else if (!ramSurfaces_.empty()) ramSurfaces_.erase(cb0Base);
    if (!ready_) return;
    // Recorded draws retain their textures until the command buffer completes.
    impl_->uploads.erase(cb0Base);
}

} // namespace host
