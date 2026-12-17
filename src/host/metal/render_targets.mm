#include "debug/debug.h"
#include "host/metal/renderer_impl.h"

namespace host {

void MetalRenderer::Impl::ClearDepthTex(id<MTLTexture> tex, float depth, int stencil, bool clearDepth) {
    EndEncoder();
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.depthAttachment.texture = tex;
    rp.depthAttachment.loadAction = clearDepth ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.depthAttachment.storeAction = MTLStoreActionStore;
    rp.depthAttachment.clearDepth = depth;
    if (tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) { // the plane not cleared keeps its contents
        rp.stencilAttachment.texture = tex;
        rp.stencilAttachment.loadAction = stencil >= 0 ? MTLLoadActionClear : MTLLoadActionLoad;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
        rp.stencilAttachment.clearStencil = uint32_t(std::max(stencil, 0)) & 0xFFu;
    }
    [[Batch() renderCommandEncoderWithDescriptor:rp] endEncoding];
    // The samples kept beside it, if any, are cleared the same way.
    if (auto it = msDepths.find((__bridge const void*)tex); it != msDepths.end()) {
        rp.depthAttachment.texture = it->second.tex;
        if (tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) rp.stencilAttachment.texture = it->second.tex;
        [[Batch() renderCommandEncoderWithDescriptor:rp] endEncoding];
        if (clearDepth) it->second.fresh = true;
    }
}

uint32_t MetalRenderer::Impl::HostSamples(uint32_t wanted) {
    while (wanted > 1u && ![dev supportsTextureSampleCount:wanted]) wanted >>= 1;
    return std::max(wanted, 1u);
}

id<MTLTexture> MetalRenderer::Impl::MakeSampleTexture(MTLPixelFormat fmt, uint32_t w, uint32_t h, uint32_t samples) {
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    d.textureType = MTLTextureType2DMultisample;
    d.sampleCount = samples;
    d.usage = MTLTextureUsageRenderTarget | (fmt == MTLPixelFormatRGBA8Unorm ? MTLTextureUsagePixelFormatView : 0);
    d.storageMode = MTLStorageModePrivate;
    return [dev newTextureWithDescriptor:d];
}

bool MetalRenderer::Impl::FillSamples(id<MTLTexture> src, id<MTLTexture> ms, uint32_t fmtKind, bool depth) {
    const uint32_t samples = uint32_t(ms.sampleCount);
    const bool stencil = depth && ms.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    auto& pipe = msFillPipes[(samples << 8) | (depth ? (stencil ? 0x81u : 0x80u) : fmtKind)];
    if (!pipe) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [blitLib newFunctionWithName:@"blit_v"];
        pd.fragmentFunction = [blitLib newFunctionWithName:(depth ? @"fill_d" : @"fill_f")];
        pd.rasterSampleCount = samples;
        if (depth) {
            pd.depthAttachmentPixelFormat = ms.pixelFormat;
            if (stencil) pd.stencilAttachmentPixelFormat = ms.pixelFormat;
        } else {
            pd.colorAttachments[0].pixelFormat = ms.pixelFormat;
        }
        NSError* err = nil;
        pipe = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pipe) { std::fprintf(stderr, "[MTL3D] sample fill pipeline: %s\n", err.localizedDescription.UTF8String); return false; }
    }
    EndEncoder();
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    if (depth) {
        rp.depthAttachment.texture = ms;
        rp.depthAttachment.loadAction = MTLLoadActionDontCare;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        if (stencil) { // NOT DONE: the stencil plane is not carried over (the samples' own is set to 0)
            rp.stencilAttachment.texture = ms;
            rp.stencilAttachment.loadAction = MTLLoadActionClear;
            rp.stencilAttachment.storeAction = MTLStoreActionStore;
        }
    } else {
        rp.colorAttachments[0].texture = ms;
        rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    }
    id<MTLRenderCommandEncoder> e = [Batch() renderCommandEncoderWithDescriptor:rp];
    if (!e) return false;
    [e setRenderPipelineState:pipe];
    if (depth) [e setDepthStencilState:DepthState(0x76u, false, 0, 0)]; // test on, always, write
    [e setFragmentTexture:src atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    return true;
}

bool MetalRenderer::Impl::PrepareSamples(RenderTarget& rt, id<MTLTexture> depth, uint32_t samples) {
    if (!rt.msColor || rt.msColor.sampleCount != samples || rt.msColor.pixelFormat != rt.color.pixelFormat) {
        rt.msColor = MakeSampleTexture(rt.color.pixelFormat, rt.width, rt.height, samples);
        rt.msSeq = ~0ull;
        if (!rt.msColor) return false;
    }
    if (rt.msSeq != rt.writeSeq) {
        if (!FillSamples(rt.color, rt.msColor, rt.fmtKind, false)) return false;
        rt.msSeq = rt.writeSeq;
    }
    MsDepth& d = msDepths[(__bridge const void*)depth];
    if (!d.tex || d.tex.sampleCount != samples) {
        d.tex = MakeSampleTexture(depth.pixelFormat, uint32_t(depth.width), uint32_t(depth.height), samples);
        d.fresh = false;
        if (!d.tex) return false;
    }
    if (!d.fresh) {
        if (!FillSamples(depth, d.tex, 0, true)) return false;
        d.fresh = true;
    }
    return true;
}

void MetalRenderer::Impl::ClearDepth(RenderTarget& rt, float depth) {
    ClearDepthTex(rt.depth, depth);
    rt.depthSeq++;
}

DepthBuffer* MetalRenderer::Impl::GetDepthBuffer(uint32_t dbBase, uint32_t w, uint32_t h, bool stencil) {
    auto it = depthBufs.find(dbBase);
    if (it != depthBufs.end() && it->second.tex && it->second.width >= w && it->second.height >= h && it->second.stencil == stencil)
        return &it->second;
    DepthBuffer old = (it != depthBufs.end()) ? it->second : DepthBuffer{};
    const uint32_t nw = std::max(w, old.width), nh = std::max(h, old.height);
    // Depth is kept as 32-bit float whatever the guest's depth format; a format with a stencil plane
    // (DB_DEPTH_INFO: 8_24, 8_24_FLOAT, X24_8_32_FLOAT) gets the host's depth format that has one.
    id<MTLTexture> tex = MakeTexture(stencil ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth32Float, nw, nh,
                                     MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLStorageModePrivate);
    if (!tex) return nullptr;
    ClearDepthTex(tex, 1.0f, 0);
    // Growing keeps both planes. NOT DONE: when the guest binds the same memory with a format of the
    // other kind (with / without stencil), the old contents are not carried over; the chip would
    // reinterpret the bytes.
    if (old.tex && old.stencil == stencil) CopyTexture(old.tex, old.width, old.height, tex, 0);
    if (FirstUse(6, stencil ? 1u : 0u))
        std::printf("[MTL3D-FEATURE] depth buffer %s a stencil plane: %08x %ux%u\n", stencil ? "with" : "without", dbBase, nw, nh);
    if (old.tex) msDepths.erase((__bridge const void*)old.tex);
    DepthBuffer& d = depthBufs[dbBase];
    d = DepthBuffer{};
    d.tex = tex; d.width = nw; d.height = nh; d.seq = old.seq + 1; d.stencil = stencil;
    return &d;
}

void MetalRenderer::Impl::ReadColor(const RenderTarget& rt, std::vector<uint8_t>& out) {
    const uint32_t rowBytes = rt.width * RtTexelBytes(rt.fmtKind);
    out.resize(size_t(rowBytes) * rt.height);
    [rt.color getBytes:out.data() bytesPerRow:rowBytes fromRegion:MTLRegionMake2D(0, 0, rt.width, rt.height) mipmapLevel:0];
}

RenderTarget* MetalRenderer::Impl::LatestRt(uint32_t base) {
    RenderTarget* best = nullptr;
    for (auto& [k, rt] : rtCache) {
        if (rt.cb0Base == base && (!best || rt.writeSeq > best->writeSeq)) best = &rt;
    }
    return best;
}

RenderTarget* MetalRenderer::Impl::GetOrCreateRenderTarget(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch,
                                      uint32_t cb0Format, uint32_t slice) {
    uint64_t key = RtKey(cb0Base, width, height, slice);
    auto it = rtCache.find(key);
    const uint32_t kind = CbFormatToKind(cb0Format);
    if (it != rtCache.end() && !CompatibleTarget(it->second.fmtKind, kind)) {
        // Rebinding the same address for BC block output must not reuse
        // an RGBA8 attachment. Keep the independent depth surface.
        auto color = MakeTexture(RtPixelFormat(kind), width, height,
                                 MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        if (!color) return nullptr;
        if (encRt == &it->second) EndEncoder();
        auto& rt = it->second;
        rt.color = color;
        rt.msColor = nil;
        rt.msSeq = ~0ull;
        rt.fmtKind = kind;
        rt.guestFmt = cb0Format;
        rt.srgbColor = rt.srgbSelfCopy = rt.selfCopy = rt.mipChain = nil;
        rt.asTex = {};
        rt.resident = rt.dirtyGpu = rt.sliced = false;
        rt.writeSeq = 0;
    }
    if (it != rtCache.end()) {
        it->second.pitch = pitch;
        return &it->second;
    }
    RenderTarget rt{};
    rt.cb0Base = cb0Base;
    rt.pitch = pitch;
    rt.width = width;
    rt.height = height;
    rt.fmtKind = kind;
    rt.guestFmt = cb0Format;
    rt.slice = slice;
    rt.color = MakeTexture(RtPixelFormat(rt.fmtKind), width, height, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    rt.depth = MakeTexture(MTLPixelFormatDepth32Float, width, height, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead,
                           MTLStorageModePrivate);
    if (!rt.color || !rt.depth) return nullptr;
    auto [ins, _] = rtCache.emplace(key, rt); // map nodes stay valid across later insertions
    ClearDepth(ins->second, 1.0f);
    return &ins->second;
}

RenderTarget* MetalRenderer::Impl::DepthOnlyTarget(uint32_t width, uint32_t height) {
    const uint32_t key = (width << 16) | height;
    auto it = depthOnlyRts.find(key);
    if (it != depthOnlyRts.end()) return &it->second;
    RenderTarget rt{};
    rt.width = width; rt.height = height; rt.pitch = width;
    rt.resident = true;
    rt.color = MakeTexture(MTLPixelFormatRGBA8Unorm, width, height, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    if (!rt.color) return nullptr;
    return &depthOnlyRts.emplace(key, rt).first->second;
}

void MetalRenderer::Impl::KickIntWrites() {
    if (!intKick) return;
    intKick = false;
    Submit();
}

void MetalRenderer::Impl::ResolveIntWrites(console::Bus& bus) {
    if (intWrites.empty()) return;
    static const bool s_hitchInt = debug::Value("hitch") != nullptr;
    const CFTimeInterval t0 = s_hitchInt ? CACurrentMediaTime() : 0;
    KickIntWrites();
    if (lastCommitted) { // nothing committed and still running otherwise: the draws have run
        o.flushReasons_[2]++;
        const CFTimeInterval w0 = CACurrentMediaTime();
        [lastCommitted waitUntilCompleted];
        { const double w = CACurrentMediaTime() - w0; stWaitSecs += w; o.gpuWaitSecs_ += w; }
        stWaits++;
        lastCommitted = nil;
    }
    std::vector<uint8_t> px;
    for (const IntWrite& w : intWrites) {
        const uint32_t eb = RtTexelBytes(w.fmtKind);
        px.resize(size_t(w.width) * w.height * eb);
        [w.color getBytes:px.data() bytesPerRow:w.width * eb fromRegion:MTLRegionMake2D(0, 0, w.width, w.height) mipmapLevel:0];
        uint8_t* dst = bus.GetPhysPtr(w.base, w.span);
        if (!dst) continue;
        // Components are stored little-endian, X first: the 16 (or 8) bytes of a texel are the block's bytes.
        for (uint32_t y = 0; y < w.height; y++) {
            for (uint32_t x = 0; x < w.width; x++) {
                const uint32_t off = ComputeTexelByteOffset(x, y, w.pitch, eb * 8u, w.tileMode, w.swizzle);
                if (off + eb <= w.span) std::memcpy(dst + off, px.data() + (size_t(y) * w.width + x) * eb, eb);
            }
        }
    }
    if (s_hitchInt) {
        static double s_secs = 0; static uint32_t s_n = 0, s_targets = 0;
        s_secs += CACurrentMediaTime() - t0; s_n++; s_targets += uint32_t(intWrites.size());
        if (s_n == 100) {
            std::printf("[HITCH] 100 compression readbacks (%u targets): %.1f ms\n", s_targets, s_secs * 1e3);
            s_secs = 0; s_n = 0; s_targets = 0;
        }
    }
    intWrites.clear();
    intLo = 0xFFFFFFFFu;
    intHi = 0;
}

void MetalRenderer::Impl::FlushRenderTarget(console::Bus& bus, uint32_t cb0Base) {
    ResolveIntWrites(bus);
    RenderTarget* latest = LatestRt(cb0Base);
    if (!latest || !latest->dirtyGpu || latest->sliced) return;
    if (IntegerTarget(latest->fmtKind)) return; // integer targets are written back after every draw
    static const bool s_hitchRb = debug::Value("hitch") != nullptr;
    const CFTimeInterval rb0 = s_hitchRb ? CACurrentMediaTime() : 0;
    const uint32_t rbDraws = batchDraws;
    Flush(2);
    RenderTarget& rt = *latest;
    if (s_hitchRb) {
        static double s_secs = 0; static uint32_t s_n = 0; static uint64_t s_px = 0, s_draws = 0;
        s_secs += CACurrentMediaTime() - rb0; s_n++; s_px += uint64_t(rt.width) * rt.height; s_draws += rbDraws;
        if (s_n == 100) {
            std::printf("[HITCH] 100 render target readbacks: waited %.1f ms for the GPU (%.0f draws pending each), %.0f pixels each; last %08x %ux%u fmt %u\n",
                        s_secs * 1e3, double(s_draws) / 100.0, double(s_px) / 100.0, rt.cb0Base, rt.width, rt.height, rt.guestFmt);
            s_secs = 0; s_n = 0; s_px = 0; s_draws = 0;
        }
    }
    uint32_t pitch = rt.pitch ? rt.pitch : rt.width;
    const bool r8 = (rt.guestFmt == 1u);  // FMT_8 target: one byte per pixel in guest RAM
    const bool rg8 = (rt.guestFmt == 7u); // FMT_8_8 target: two bytes per pixel in guest RAM
    const uint32_t bpp = r8 ? 1u : rg8 ? 2u : 4u;
    uint8_t* guestCb = bus.GetPhysPtr(rt.cb0Base, pitch * rt.height * bpp);
    if (!guestCb) return;

    std::vector<uint8_t> px;
    ReadColor(rt, px);
    std::vector<uint8_t> row8((r8 || rg8) ? rt.width * 4u : 0u);
    for (uint32_t y = 0; y < rt.height; y++) {
        const uint8_t* srcRow = px.data() + size_t(y) * rt.width * RtTexelBytes(rt.fmtKind);
        if (rt.fmtKind == 4u) {
            std::memcpy(guestCb + y * pitch * 4u, srcRow, rt.width * 4u);
        } else if (r8) {
            RtRowToRgba8(rt.fmtKind, srcRow, row8.data(), rt.width);
            for (uint32_t x = 0; x < rt.width; x++) guestCb[y * pitch + x] = row8[x * 4u];
        } else if (rg8) {
            RtRowToRgba8(rt.fmtKind, srcRow, row8.data(), rt.width);
            uint8_t* dst = guestCb + y * pitch * 2u;
            for (uint32_t x = 0; x < rt.width; x++) {
                dst[x * 2u] = row8[x * 4u];
                dst[x * 2u + 1u] = row8[x * 4u + 1u];
            }
        } else {
            RtRowToRgba8(rt.fmtKind, srcRow, guestCb + y * pitch * 4u, rt.width);
        }
    }
    rt.dirtyGpu = false;
}

bool MetalRenderer::Impl::ReadRenderTargetRgba8(uint32_t cb0Base, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    RenderTarget* latest = LatestRt(cb0Base);
    if (!latest || !latest->resident || !latest->dirtyGpu || latest->sliced || !latest->color || latest->fmtKind != 0u)
        return false;
    if (w > latest->width || h > latest->height) return false;
    Flush(2);
    out.resize(size_t(w) * h * 4u);
    [latest->color getBytes:out.data() bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    return true;
}

bool MetalRenderer::Impl::GpuClear(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, bool srgb, const float rgba[4]) {
    if (cb0Base == 0 || width == 0 || height == 0 || width > kMaxSurface || height > kMaxSurface) return false;
    if (IntegerTarget(CbFormatToKind(cb0Format))) return false;
    RenderTarget* rt = GetOrCreateRenderTarget(cb0Base, width, height, pitch, cb0Format);
    if (!rt) return false;
    float c[4];
    for (int i = 0; i < 4; i++) c[i] = (rt->fmtKind == 1u) ? rgba[i] : std::min(1.0f, std::max(0.0f, rgba[i]));
    EndEncoder();
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt->ColorView(srgb);
    if (!rp.colorAttachments[0].texture) return false;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]);
    [[Batch() renderCommandEncoderWithDescriptor:rp] endEncoding];
    if (rt->msColor) { // its samples too, so that the next multisampled pass need not fill them
        rp.colorAttachments[0].texture = srgb && rt->fmtKind == 0u ? [rt->msColor newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB] : rt->msColor;
        [[Batch() renderCommandEncoderWithDescriptor:rp] endEncoding];
        rt->msSeq = writeSeq + 1u; // (the number given just below)
    }
    rt->resident = true; // GPU-authoritative without uploading guest RAM
    rt->dirtyGpu = true;
    rt->writeSeq = ++writeSeq;
    return true;
}

bool MetalRenderer::Impl::GpuClearDepth(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, float depth, uint32_t dbBase,
                                        bool dbStencil, int stencil, bool clearDepth) {
    if (width == 0 || height == 0 || width > kMaxSurface || height > kMaxSurface) return false;
    depth = std::min(1.0f, std::max(0.0f, depth));
    if (dbBase) {
        DepthBuffer* d = GetDepthBuffer(dbBase, width, height, dbStencil);
        if (!d) return false;
        if (stencil >= 0 && FirstUse(4, 2u)) std::printf("[MTL3D-FEATURE] stencil clear to %d (depth buffer %08x)\n", stencil, dbBase);
        ClearDepthTex(d->tex, depth, dbStencil ? stencil : -1, clearDepth);
        d->seq++;
        return true;
    }
    if (cb0Base == 0 || !clearDepth) return false;
    RenderTarget* rt = GetOrCreateRenderTarget(cb0Base, width, height, pitch, cb0Format);
    if (!rt) return false;
    ClearDepth(*rt, depth);
    return true;
}

bool MetalRenderer::Impl::GpuBlit(uint32_t dstBase, uint32_t dstW, uint32_t dstH, uint32_t dstPitch, uint32_t dstFormat, uint32_t srcBase, uint32_t srcW, uint32_t srcH,
                                  bool resolve) {
    if (srcBase == dstBase || IntegerTarget(CbFormatToKind(dstFormat))) return false;
    auto sit = rtCache.find(RtKey(srcBase, srcW, srcH));
    RenderTarget* src = (sit != rtCache.end()) ? &sit->second : LatestRt(srcBase);
    if (!src || !src->resident) return false;
    if (dstBase == 0 || dstW == 0 || dstH == 0 || dstW > kMaxSurface || dstH > kMaxSurface) return false;
    RenderTarget* dst = GetOrCreateRenderTarget(dstBase, dstW, dstH, dstPitch, dstFormat);
    if (!dst || dst == src || IntegerTarget(dst->fmtKind)) return false;
    if (resolve) {
        // The resolve copies pixel for pixel: the part both surfaces have, unscaled and unfiltered. (A surface's
        // samples are averaged into it at the end of every pass already.) The rest of a larger
        // destination is kept, which means it has to hold its guest contents first.
        const uint32_t cw = std::min({srcW, src->width, dst->width}), ch = std::min({srcH, src->height, dst->height});
        if (FirstUse(5, 8u))
            std::printf("[MTL3D-FEATURE] resolve copy %08x %ux%u -> %08x %ux%u (%ux%u copied)\n", srcBase, src->width, src->height, dstBase, dst->width, dst->height, cw, ch);
        if (cw < dst->width || ch < dst->height) {
            if (!dst->resident) return false; // not held by the renderer yet: the caller copies in guest memory
            ScaledCopy(src->color, cw, ch, dst->color, dst->fmtKind, true, cw, ch);
        } else {
            ScaledCopy(src->color, cw, ch, dst->color, dst->fmtKind, true);
        }
    } else {
        ScaledCopy(src->color, std::min(srcW, src->width), std::min(srcH, src->height), dst->color, dst->fmtKind, false);
    }
    dst->resident = true;
    dst->dirtyGpu = true;
    dst->writeSeq = ++writeSeq;
    return true;
}

} // namespace host
