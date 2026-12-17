#include "debug/debug.h"
#include "host/metal/renderer_impl.h"

namespace host {

id<MTLSamplerState> MetalRenderer::Impl::GuestSampler(const console::RegFile& regs, uint32_t base) {
    const uint32_t word0 = RegGet(regs, base);
    const uint32_t word1 = RegGet(regs, base + 4u);
    const uint64_t key = (uint64_t(word1) << 32) | (word0 & 0x3E7E3Fu); // clamp x (0-2), clamp y (3-5), mag (9-11), min (12-14), mip (17-18), max aniso (19-21)
    auto it = samplerCache.find(key);
    if (it != samplerCache.end()) return it->second;
    auto addr = [](uint32_t c) {
        switch (c) {
        case 0: return MTLSamplerAddressModeRepeat;
        case 1: return MTLSamplerAddressModeMirrorRepeat;
        case 3: case 5: case 7: return MTLSamplerAddressModeMirrorClampToEdge;
        default: return MTLSamplerAddressModeClampToEdge;
        }
    };
    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.sAddressMode = addr(word0 & 7u);
    sd.tAddressMode = addr((word0 >> 3) & 7u);
    sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.magFilter = ((word0 >> 9) & 7u) == 0u ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    sd.minFilter = ((word0 >> 12) & 7u) == 0u ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    // MIP_FILTER: 0 = base level only, 1 = nearest level, 2 = blend two levels
    const uint32_t mip = (word0 >> 17) & 3u;
    sd.mipFilter = mip == 0u ? MTLSamplerMipFilterNotMipmapped : mip == 1u ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear;
    // SQ_TEX_SAMPLER_WORD1 stores two unsigned 4.6 clamps and a signed 6.6 bias.
    if (mip) {
        sd.lodMinClamp = float(word1 & 1023u) / 64.0f;
        sd.lodMaxClamp = std::max(sd.lodMinClamp, float((word1 >> 10) & 1023u) / 64.0f);
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
        if (@available(macOS 26.0, *)) {
            sd.lodBias = std::clamp(float(int32_t(word1) >> 20) / 64.0f, -16.0f, 15.984375f);
        }
#endif
    }
    // Anisotropic min/mag filters (values 2 and 3) take their sample count from MAX_ANISO_RATIO (1 << n).
    if (((word0 >> 9) & 7u) >= 2u || ((word0 >> 12) & 7u) >= 2u) sd.maxAnisotropy = std::min<NSUInteger>(16u, 1u << ((word0 >> 19) & 7u));
    id<MTLSamplerState> st = [dev newSamplerStateWithDescriptor:sd];
    if (!st) st = linearSampler;
    samplerCache.emplace(key, st);
    return st;
}

id<MTLTexture> MetalRenderer::Impl::MakeTexture(MTLPixelFormat fmt, uint32_t w, uint32_t h, MTLTextureUsage usage,
                           MTLStorageMode storage) {
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    d.usage = usage;
    d.storageMode = storage;
    return [dev newTextureWithDescriptor:d];
}

id<MTLTexture> MetalRenderer::Impl::MakeArrayTexture(MTLPixelFormat fmt, uint32_t w, uint32_t h, uint32_t layers, MTLTextureUsage usage,
                                MTLStorageMode storage, bool mips) {
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:mips];
    d.textureType = MTLTextureType2DArray;
    d.arrayLength = layers;
    d.usage = usage;
    d.storageMode = storage;
    return [dev newTextureWithDescriptor:d];
}

void MetalRenderer::Impl::CopyToSlice(id<MTLTexture> src, uint32_t w, uint32_t h, id<MTLTexture> dst, uint32_t slice) {
    stCopies++;
    EndEncoder();
    id<MTLBlitCommandEncoder> b = [Batch() blitCommandEncoder];
    [b copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
             toTexture:dst destinationSlice:slice destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [b endEncoding];
}

void MetalRenderer::Impl::CopyDepthPlane(id<MTLTexture> src, uint32_t w, uint32_t h, id<MTLTexture> dst, uint32_t slice) {
    if (src.pixelFormat == dst.pixelFormat) { CopyToSlice(src, w, h, dst, slice); return; }
    // A depth buffer with a stencil plane, copied to a depth-only texture for sampling: the host copies
    // one plane of such a texture only by way of a buffer.
    const size_t bytes = size_t(w) * h * 4u;
    if (!depthStage || depthStage.length < bytes)
        depthStage = [dev newBufferWithLength:bytes options:MTLResourceStorageModePrivate]; // commands recorded with the old one keep it
    if (!depthStage) return;
    stCopies++;
    EndEncoder();
    id<MTLBlitCommandEncoder> b = [Batch() blitCommandEncoder];
    [b copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
              toBuffer:depthStage destinationOffset:0 destinationBytesPerRow:w * 4u destinationBytesPerImage:bytes
               options:MTLBlitOptionDepthFromDepthStencil];
    [b copyFromBuffer:depthStage sourceOffset:0 sourceBytesPerRow:w * 4u sourceBytesPerImage:bytes sourceSize:MTLSizeMake(w, h, 1)
            toTexture:dst destinationSlice:slice destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [b endEncoding];
}

CachedTexture* MetalRenderer::Impl::GetOrCreateArrayTexture(console::Bus& bus, uint32_t layers, uint32_t w2, uint32_t w3, uint32_t w4, uint32_t w5, uint32_t texW, uint32_t texH,
                                       uint32_t pitch, uint32_t tileMode, uint32_t dataFmt, uint32_t physAddr, uint32_t bankSwizzle,
                                       const std::unordered_set<uint32_t>* linearCbBases) {
    const bool isRtBase = linearCbBases && linearCbBases->count(w2 << 8) != 0;
    const uint64_t akey = (uint64_t(w2) << 32) ^ (uint64_t(layers) << 26) ^ (uint64_t(texW) << 13) ^ texH;
    static uint32_t s_log = 0;
    if (!isRtBase) {
        DepthBuffer* d0 = nullptr; uint64_t ver = 0;
        for (uint32_t z = 0; z < layers; z++) {
            auto it = depthBufs.find(physAddr + z);
            if (it == depthBufs.end() || !it->second.tex) continue;
            if (!d0) d0 = &it->second;
            ver = ver * 1000003ull + it->second.seq + 1u + z;
        }
        if (d0 && d0->width >= texW && d0->height >= texH) {
            AliasTexture& al = arrayCache[akey ^ (1ull << 62)];
            if (!al.tex.tex || al.tex.width != d0->width || al.tex.height != d0->height) {
                al.tex.tex = MakeArrayTexture(MTLPixelFormatDepth32Float, d0->width, d0->height, layers,
                                              MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, MTLStorageModePrivate);
                if (!al.tex.tex) { arrayCache.erase(akey ^ (1ull << 62)); return &dummyTex; }
                al.tex.width = d0->width; al.tex.height = d0->height; al.tex.isArray = true;
                al.srcSeq = ~0ull;
                for (uint32_t z = 0; z < layers; z++) { // layers never drawn read as the far plane
                    EndEncoder();
                    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.depthAttachment.texture = al.tex.tex;
                    rp.depthAttachment.slice = z;
                    rp.depthAttachment.loadAction = MTLLoadActionClear;
                    rp.depthAttachment.storeAction = MTLStoreActionStore;
                    rp.depthAttachment.clearDepth = 1.0;
                    [[Batch() renderCommandEncoderWithDescriptor:rp] endEncoding];
                }
                if (s_log++ < 16) std::printf("[MTL3D-ARRAY] depth array %08x %ux%u x%u\n", physAddr, texW, texH, layers);
            }
            al.tex.su = float(texW) / float(d0->width);  al.tex.sv = float(texH) / float(d0->height);
            al.tex.mu = (float(texW) - 0.5f) / float(d0->width); al.tex.mv = (float(texH) - 0.5f) / float(d0->height);
            if (al.srcSeq != ver) {
                for (uint32_t z = 0; z < layers; z++) {
                    auto it = depthBufs.find(physAddr + z);
                    if (it == depthBufs.end() || !it->second.tex) continue;
                    stDepthCopies++;
                    CopyDepthPlane(it->second.tex, std::min(it->second.width, d0->width), std::min(it->second.height, d0->height), al.tex.tex, z);
                }
                al.srcSeq = ver;
                al.tex.version++;
            }
            return &al.tex;
        }
    } else {
        RenderTarget* s0 = nullptr; uint64_t ver = 0;
        for (uint32_t z = 0; z < layers; z++) {
            auto zit = rtCache.find(RtKey(w2 << 8, texW, texH, z));
            if (zit == rtCache.end() || !zit->second.resident) continue;
            if (!s0) s0 = &zit->second;
            ver = ver * 1000003ull + zit->second.writeSeq + 1u + z;
        }
        if (s0) {
            const uint64_t k = akey ^ (2ull << 62) ^ (uint64_t(s0->fmtKind) << 60);
            AliasTexture& al = arrayCache[k];
            if (!al.tex.tex) {
                al.tex.tex = MakeArrayTexture(RtPixelFormat(s0->fmtKind), texW, texH, layers, MTLTextureUsageShaderRead, MTLStorageModeShared);
                if (!al.tex.tex) { arrayCache.erase(k); return &dummyTex; }
                al.tex.width = texW; al.tex.height = texH; al.tex.isArray = true;
                std::vector<uint8_t> zero(size_t(texW) * texH * RtTexelBytes(s0->fmtKind), 0);
                for (uint32_t z = 0; z < layers; z++)
                    [al.tex.tex replaceRegion:MTLRegionMake2D(0, 0, texW, texH) mipmapLevel:0 slice:z withBytes:zero.data()
                                  bytesPerRow:texW * RtTexelBytes(s0->fmtKind) bytesPerImage:zero.size()];
                al.srcSeq = ~0ull;
                if (s_log++ < 16) std::printf("[MTL3D-ARRAY] target array %08x %ux%u x%u kind %u\n", w2 << 8, texW, texH, layers, s0->fmtKind);
            }
            if (al.srcSeq != ver) {
                for (uint32_t z = 0; z < layers; z++) {
                    auto zit = rtCache.find(RtKey(w2 << 8, texW, texH, z));
                    if (zit == rtCache.end() || !zit->second.resident || zit->second.fmtKind != s0->fmtKind) continue;
                    stSliceCopies++;
                    CopyToSlice(zit->second.color, texW, texH, al.tex.tex, z);
                }
                al.srcSeq = ver;
                al.tex.version++;
            }
            return &al.tex;
        }
    }
    // Texture data in guest memory: one tiled image per layer, one after the other.
    const bool bc = (dataFmt >= 49u && dataFmt <= 53u);
    const uint32_t elemW = bc ? std::max(pitch / 4u, (texW + 3u) / 4u) : std::max(pitch, texW);
    const uint32_t elemH = bc ? (texH + 3u) / 4u : texH;
    const uint32_t elemBytes = TexelBytes(dataFmt);
    const TexHost host = TexHostFor(dataFmt, w4, float32Filter);
    const uint32_t tb = TexHostBytes(host); // bytes of a converted texel
    if (elemBytes == 0 || size_t(texW) * texH * 4u * layers > kMaxTexBytes * 2u) {
        if (s_log++ < 16) std::printf("[MTL3D-ARRAY] not handled: %08x %ux%u x%u fmt %u tile %u\n", physAddr, texW, texH, layers, dataFmt, tileMode);
        return &dummyTex;
    }
    const uint32_t hAlign = (tileMode >= 4u) ? 16u : (tileMode >= 2u) ? 8u : 1u;
    const uint32_t sliceBytes = elemW * ((elemH + hAlign - 1u) / hAlign * hAlign) * elemBytes;
    const TextureView key{texW, texH, 0x200u | layers, pitch, tileMode, bankSwizzle, dataFmt, w4, w3, w5 & 0xFu};
    CachedTexture& cached = uploads[physAddr][key];
    if (cached.tex && HashStillFresh(cached)) return &cached;
    uint64_t h = 1469598103934665603ull;
    const uint64_t span = uint64_t(sliceBytes) * layers;
    const uint8_t* p = bus.GetPhysPtr(physAddr, uint32_t(span));
    if (!p || span < 8u) return &dummyTex;
    // One row-ordered layer without mip levels: compared byte for byte against the copy kept from the
    // last upload. (The Wii U Menu's 2048x2048 glyph page gets single glyphs drawn into it while in
    // use; converting all of it again for each took most of a frame.)
    const bool rowOrdered = layers == 1u && tileMode <= 1u && !bc && (w5 & 0xFu) == 0u && span <= (4u << 20);
    if (rowOrdered && cached.tex && cached.shadow.size() == span) {
        cached.lastHashDraw = o.drawsExecuted_; cached.lastHashFrame = frameEpoch;
        o.texHashBytes_ += span;
        if (std::memcmp(p, cached.shadow.data(), span) == 0) return &cached;
        const uint32_t rowBytes = elemW * elemBytes;
        uint32_t y0 = 0, y1 = texH;
        while (y0 < texH && std::memcmp(p + size_t(y0) * rowBytes, cached.shadow.data() + size_t(y0) * rowBytes, rowBytes) == 0) y0++;
        while (y1 > y0 && std::memcmp(p + size_t(y1 - 1u) * rowBytes, cached.shadow.data() + size_t(y1 - 1u) * rowBytes, rowBytes) == 0) y1--;
        if (y1 <= y0) return &cached;
        const uint32_t rows = y1 - y0;
        // Keep the copy first: bytes the guest writes during the conversion then show up as a difference.
        std::memcpy(cached.shadow.data() + size_t(y0) * rowBytes, p + size_t(y0) * rowBytes, size_t(rows) * rowBytes);
        std::vector<uint8_t> part;
        UntileTexture(bus, physAddr + y0 * rowBytes, texW, rows, pitch, dataFmt, tileMode, bankSwizzle, w4, host, part);
        id<MTLTexture> stage = part.size() >= size_t(texW) * rows * tb
            ? MakeTexture(cached.tex.pixelFormat, texW, rows, MTLTextureUsageShaderRead) : nil;
        if (stage) {
            [stage replaceRegion:MTLRegionMake2D(0, 0, texW, rows) mipmapLevel:0 withBytes:part.data() bytesPerRow:texW * tb];
            // Copied in command order: draws recorded before this point still see the old rows.
            EndEncoder();
            id<MTLBlitCommandEncoder> b = [Batch() blitCommandEncoder];
            [b copyFromTexture:stage sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(texW, rows, 1)
                     toTexture:cached.tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, y0, 0)];
            [b endEncoding];
            cached.version++;
            o.texUploads_++;
            o.texUploadBytes_ += uint64_t(texW) * rows * 4u;
            return &cached;
        }
        cached.shadow.clear(); // could not stage it: convert the whole texture below
    }
    if (rowOrdered) {
        h = 1; // not used for these: the copy decides
    } else if (span <= (4u << 20)) {
        // Every byte counts: a sampled hash can step over a thin glyph.
        h = Crc4(p, span, 0);
        o.texHashBytes_ += span;
    } else {
        const uint64_t step = std::max<uint64_t>(8u, (span / 16384u) & ~7ull);
        for (uint64_t i = 0; i + 8u <= span; i += step) { uint64_t v; std::memcpy(&v, p + i, 8); h = (h ^ v) * 1099511628211ull; }
    }
    cached.lastHashDraw = o.drawsExecuted_; cached.lastHashFrame = frameEpoch;
    if (cached.tex && !rowOrdered && cached.contentHash == h) return &cached;
    const bool mips = (w5 & 0xFu) != 0u;
    const MTLPixelFormat pf8 = HostTexFormat(host, w4, dataFmt);
    id<MTLTexture> t = MakeArrayTexture(pf8, texW, texH, layers, MTLTextureUsageShaderRead, MTLStorageModeShared, mips);
    if (!t) return &dummyTex;
    std::vector<uint8_t> face;
    for (uint32_t f = 0; f < layers; f++) {
        // 2D macro-tiled slices rotate the pipe/bank swizzle by 2 per slice (as for cube faces).
        const uint32_t swz = (tileMode >= 4u) ? ((bankSwizzle + 2u * f) & 7u) : bankSwizzle;
        UntileTexture(bus, physAddr + sliceBytes * f, texW, texH, pitch, dataFmt, tileMode, swz, w4, host, face);
        if (face.size() < size_t(texW) * texH * tb) return &dummyTex;
        [t replaceRegion:MTLRegionMake2D(0, 0, texW, texH) mipmapLevel:0 slice:f withBytes:face.data() bytesPerRow:texW * tb bytesPerImage:size_t(texW) * texH * tb];
    }
    if (mips) {
        // The smaller levels are filtered here from level 0, not read from the guest's own mip data
        // (the layout of an array's mip levels has not been checked against the real library yet).
        EndEncoder();
        id<MTLBlitCommandEncoder> b = [Batch() blitCommandEncoder];
        [b generateMipmapsForTexture:t];
        [b endEncoding];
    }
    if (s_log++ < 16) std::printf("[MTL3D-ARRAY] memory array %08x %ux%u x%u fmt %u tile %u%s\n", physAddr, texW, texH, layers, dataFmt, tileMode, mips ? " (mips filtered)" : "");
    cached.tex = t; cached.width = texW; cached.height = texH; cached.isArray = true; cached.contentHash = h;
    if (rowOrdered) cached.shadow.assign(p, p + span); else cached.shadow.clear();
    cached.version++;
    return &cached;
}

id<MTLTexture> MetalRenderer::Impl::EnsureCube(CachedTexture* ct) {
    if (!ct || !ct->tex || ct->height == 0 || ct->width != ct->height * 6u) return nil;
    const uint32_t n = ct->height;
    if (!ct->cube) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:ct->tex.pixelFormat size:n mipmapped:(n > 1u)];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModePrivate;
        ct->cube = [dev newTextureWithDescriptor:d];
        ct->cubeVersion = ~0ull;
        if (!ct->cube) return nil;
    }
    if (ct->cubeVersion != ct->version) {
        EndEncoder();
        id<MTLBlitCommandEncoder> b = [Batch() blitCommandEncoder];
        for (uint32_t f = 0; f < 6u; f++) {
            [b copyFromTexture:ct->tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(f * n, 0, 0) sourceSize:MTLSizeMake(n, n, 1)
                     toTexture:ct->cube destinationSlice:f destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
        stMips++;
        if (ct->cube.mipmapLevelCount > 1u) [b generateMipmapsForTexture:ct->cube];
        [b endEncoding];
        ct->cubeVersion = ct->version;
    }
    return ct->cube;
}

void MetalRenderer::Impl::CopyTexture(id<MTLTexture> src, uint32_t w, uint32_t h, id<MTLTexture> dst, uint32_t dstX) {
    stCopies++;
    EndEncoder();
    id<MTLBlitCommandEncoder> b = [Batch() blitCommandEncoder];
    [b copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
             toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(dstX, 0, 0)];
    [b endEncoding];
}

void MetalRenderer::Impl::ScaledCopy(id<MTLTexture> src, uint32_t srcW, uint32_t srcH, id<MTLTexture> dst, uint32_t dstKind, bool nearest,
                                     uint32_t dstW, uint32_t dstH) {
    EndEncoder();
    const bool part = dstW != 0u && dstH != 0u && (dstW < dst.width || dstH < dst.height);
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = dst;
    rp.colorAttachments[0].loadAction = part ? MTLLoadActionLoad : MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [Batch() renderCommandEncoderWithDescriptor:rp];
    if (part) [e setViewport:(MTLViewport){0.0, 0.0, double(dstW), double(dstH), 0.0, 1.0}];
    [e setRenderPipelineState:blitPipe[dstKind]];
    [e setFragmentTexture:src atIndex:0];
    [e setFragmentSamplerState:(nearest ? nearestSampler : linearSampler) atIndex:0];
    float scale[2] = { float(srcW) / float(src.width), float(srcH) / float(src.height) };
    [e setFragmentBytes:scale length:sizeof scale atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}

bool MetalRenderer::Impl::HashStillFresh(const CachedTexture& t) const {
    const uint64_t d = o.drawsExecuted_ - t.lastHashDraw;
    return d < 256u || (t.lastHashFrame == frameEpoch && d < 2048u);
}

CachedTexture* MetalRenderer::Impl::DepthAsTexture(uint32_t dbBase, uint32_t texW, uint32_t texH) {
    auto it = depthBufs.find(dbBase);
    if (it == depthBufs.end() || !it->second.tex) return nullptr;
    DepthBuffer& d = it->second;
    if (d.width < texW || d.height < texH) return nullptr;
    if (!d.asTex.tex) {
        d.asTex.tex = MakeTexture(MTLPixelFormatDepth32Float, d.width, d.height, MTLTextureUsageShaderRead, MTLStorageModePrivate);
        if (!d.asTex.tex) return nullptr;
        d.asTex.width = d.width; d.asTex.height = d.height;
        d.asTexSeq = ~0ull;
    }
    // The image can be smaller than the buffer that holds it.
    d.asTex.su = float(texW) / float(d.width);  d.asTex.sv = float(texH) / float(d.height);
    d.asTex.mu = (float(texW) - 0.5f) / float(d.width); d.asTex.mv = (float(texH) - 0.5f) / float(d.height);
    if (d.asTexSeq != d.seq) {
        stDepthCopies++;
        CopyDepthPlane(d.tex, d.width, d.height, d.asTex.tex, 0);
        d.asTexSeq = d.seq;
    }
    return &d.asTex;
}

id<MTLTexture> MetalRenderer::Impl::ColorMipChain(RenderTarget& rt, uint32_t tile, uint32_t w3, uint32_t last, bool srgb) {
    if (!last || !w3 || (tile != 4 && tile != 2) || rt.fmtKind != 0) return nil;
    RenderTarget* levels[16] = {&rt};
    uint32_t count = 1, off = 0;
    auto pow2 = [](uint32_t n) { uint32_t p = 1; while (p < n) p *= 2; return p; };
    while (count <= last && (std::max(rt.width, rt.height) >> count)) {
        const uint32_t w = std::max(1u, rt.width >> count), h = std::max(1u, rt.height >> count);
        constexpr uint32_t rgbaPitch = MacroPitchAlignment(4);
        const bool macro = tile == 4 && pow2(w) >= rgbaPitch && pow2(h) >= 16;
        const uint32_t align = macro ? 2048 : 256;
        off = (off + align - 1) & ~(align - 1);
        const uint32_t addr = ((macro ? w3 & ~7u : w3) << 8) + off;
        RenderTarget* src = LatestRt(addr);
        if (!src || !src->resident || src->fmtKind != 0 || src->width < w || src->height < h ||
            src->width > std::max(macro ? rgbaPitch : 8u, pow2(w)) || src->height > std::max(macro ? 16u : 8u, pow2(h))) break;
        levels[count++] = src;
        off += std::max(macro ? rgbaPitch : 8u, pow2(w)) * std::max(macro ? 16u : 8u, pow2(h)) * 4u;
    }
    if (count == 1) return nil;
    const auto format = srgb ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
    const bool allocate = !rt.mipChain || rt.mipChain.mipmapLevelCount != count || rt.mipChain.pixelFormat != format;
    if (allocate) {
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:rt.width height:rt.height mipmapped:NO];
        desc.mipmapLevelCount = count;
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModePrivate;
        rt.mipChain = [dev newTextureWithDescriptor:desc];
        if (!rt.mipChain) return nil;
    }
    id<MTLBlitCommandEncoder> blit = nil;
    for (uint32_t i = 0; i < count; ++i) {
        if (!allocate && rt.mipWrites[i] == levels[i]->writeSeq) continue;
        if (!blit) { EndEncoder(); blit = [Batch() blitCommandEncoder]; }
        const auto size = MTLSizeMake(std::max(1u, rt.width >> i), std::max(1u, rt.height >> i), 1);
        [blit copyFromTexture:levels[i]->ColorView(srgb) sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                   sourceSize:size toTexture:rt.mipChain destinationSlice:0 destinationLevel:i destinationOrigin:MTLOriginMake(0,0,0)];
        rt.mipWrites[i] = levels[i]->writeSeq;
        stCopies++;
    }
    [blit endEncoding];
    return rt.mipChain;
}

CachedTexture* MetalRenderer::Impl::GetOrCreateTexture(console::Bus& bus, uint32_t texSlot, const console::RegFile& regs,
                                  const std::unordered_set<uint32_t>* linearCbBases) {
    uint32_t base = 0x38000u + texSlot * 7u * 4u;
    uint32_t w0 = RegGet(regs, base + 0);
    uint32_t w1 = RegGet(regs, base + 4);
    uint32_t w2 = RegGet(regs, base + 8);
    uint32_t w4 = RegGet(regs, base + 16);
    uint32_t texW = ((w0 >> 19) & 0x1FFFu) + 1u;
    uint32_t texH = (w1 & 0x1FFFu) + 1u;
    uint32_t pitch = (((w0 >> 8) & 0x7FFu) + 1u) * 8u;
    uint32_t tileMode = (w0 >> 3) & 0xFu;
    uint32_t dataFmt = (w1 >> 26) & 0x3Fu;
    uint32_t physAddr = (tileMode >= 4u) ? ((w2 & ~7u) << 8) : (w2 << 8);
    uint32_t bankSwizzle = (tileMode >= 4u) ? (w2 & 7u) : 0u;
    if (physAddr == 0 || texW > kMaxSurface || texH > kMaxSurface) return &dummyTex;
    if (__builtin_expect(!intWrites.empty(), 0)) {
        // A queued compression result must be in guest memory before it is sampled. The test is by
        // address range (base image and mip chain) and errs on the side of copying.
        const uint64_t len = uint64_t(pitch) * texH * 16u;
        const uint32_t mipAddr = RegGet(regs, base + 12) << 8;
        if ((physAddr < intHi && uint64_t(physAddr) + len > intLo) || (mipAddr < intHi && uint64_t(mipAddr) + len > intLo))
            ResolveIntWrites(bus);
    }
    if (const uint32_t arr = TexDepth3D(regs, texSlot); arr & 0x200u)
        return GetOrCreateArrayTexture(bus, arr & 0xFFu, w2, RegGet(regs, base + 12), w4, RegGet(regs, base + 20), texW, texH, pitch, tileMode, dataFmt,
                                       physAddr, bankSwizzle, linearCbBases);
    if (!depthBufs.empty() && depthBufs.count(physAddr) != 0) {
        // The same address can serve as a colour target at one point of a frame and as a depth buffer at
        // another. A 32-bit float view for which no colour target of that size exists is the depth buffer.
        const bool colourHere = linearCbBases != nullptr && linearCbBases->count(w2 << 8) != 0;
        if (!colourHere || (dataFmt == 14u && rtCache.find(RtKey(w2 << 8, texW, texH)) == rtCache.end())) {
            if (CachedTexture* dt = DepthAsTexture(physAddr, texW, texH)) return dt;
        }
    }
    if (uint32_t d3raw = TexDepth3D(regs, texSlot), d3 = (d3raw == 0x100u) ? 6u : d3raw; d3 > 1u && d3 <= 64u && linearCbBases && linearCbBases->count(w2 << 8) != 0) {
        // 3D texture or cubemap rendered slice by slice (color-grading LUT, environment probe): gather the slice targets into the
        // same side-by-side atlas layout the shader expects for CPU-supplied 3D textures.
        RenderTarget* s0 = nullptr;
        uint64_t newest = 0;
        for (uint32_t z = 0; z < d3; z++) {
            auto zit = rtCache.find(RtKey(w2 << 8, texW, texH, z));
            if (zit == rtCache.end() || !zit->second.resident) continue;
            if (!s0) s0 = &zit->second;
            newest = std::max(newest, zit->second.writeSeq);
        }
        if (s0) {
            uint64_t akey = RtKey(w2 << 8, texW, texH, 63u) | (uint64_t(s0->fmtKind & 1u) << 63);
            AliasTexture& al = aliasCache[akey];
            if (!al.tex.tex) {
                al.tex.tex = MakeTexture(RtPixelFormat(s0->fmtKind), texW * d3, texH, MTLTextureUsageShaderRead);
                if (!al.tex.tex) { aliasCache.erase(akey); return &dummyTex; }
                al.tex.width = texW * d3; al.tex.height = texH;
                std::vector<uint8_t> zero(size_t(texW) * d3 * texH * RtTexelBytes(s0->fmtKind), 0);
                [al.tex.tex replaceRegion:MTLRegionMake2D(0, 0, texW * d3, texH) mipmapLevel:0 withBytes:zero.data()
                              bytesPerRow:texW * d3 * RtTexelBytes(s0->fmtKind)];
                al.srcSeq = ~0ull;
            }
            if (al.srcSeq != newest) {
                for (uint32_t z = 0; z < d3; z++) {
                    auto zit = rtCache.find(RtKey(w2 << 8, texW, texH, z));
                    if (zit == rtCache.end() || !zit->second.resident || zit->second.fmtKind != s0->fmtKind) continue;
                    stSliceCopies++;
                    CopyTexture(zit->second.color, texW, texH, al.tex.tex, z * texW);
                }
                al.srcSeq = newest;
                al.tex.version++;
            }
            return &al.tex;
        }
    } else if (linearCbBases && linearCbBases->count(w2 << 8) != 0) {
        // Render-to-texture: sample the GPU-resident render target directly (no readback + re-upload).
        auto rit = rtCache.find(RtKey(w2 << 8, texW, texH));
        if (rit != rtCache.end() && rit->second.resident && rit->second.pitch == pitch && rit->second.width == texW && rit->second.height == texH) {
            const bool srgb = (w4 & (1u << 11)) != 0;
            id<MTLTexture> chain = nil;
            if (dataFmt == 26 && !(w4 >> 28))
                chain = ColorMipChain(rit->second, tileMode, RegGet(regs, base + 12), RegGet(regs, base + 20) & 15u, srgb);
            rit->second.asTex.tex = chain ? chain : rit->second.ColorView(srgb);
            rit->second.asTex.width = texW;
            rit->second.asTex.height = texH;
            rit->second.asTex.su = rit->second.asTex.sv = 1.0f;
            rit->second.asTex.mu = rit->second.asTex.mv = 1e30f;
            return &rit->second.asTex;
        }
        // Sampled size smaller than the render target at that address (e.g. 1280x504 view of a 1280x512 target):
        // copy the sub-rectangle on the GPU into a cached alias texture, refreshed when the target is rewritten.
        // The same address can be recycled for a smaller CPU-uploaded texture.
        // A view of the old target must still have its original row stride.
        RenderTarget* src = LatestRt(w2 << 8);
        {
            static const bool s_texLogAll = debug::Value("gpu.tex.log") != nullptr;
            static uint32_t s_n = 0;
            static const uint32_t s_only = s_texLogAll ? uint32_t(std::strtoul(debug::Value("gpu.tex.log"), nullptr, 16)) : 0u;
            if (s_texLogAll && (s_only <= 1u || s_only == (w2 << 8)) && s_n++ < 40)
                std::printf("[MTL3D-TEX] target %08x sampled as %ux%u pitch %u fmt %u: exact entry %s; latest %s %ux%u pitch %u kind %u resident %d\n",
                            w2 << 8, texW, texH, pitch, dataFmt, rit != rtCache.end() ? "found" : "none", src ? "is" : "none",
                            src ? src->width : 0, src ? src->height : 0, src ? src->pitch : 0, src ? unsigned(src->fmtKind) : 0, src ? int(src->resident) : 0);
        }
        if (src && src->pitch == pitch && src->resident && src->width >= texW && src->height >= texH) {
            // Repeat and mirrored repeat must wrap at the logical edge, including the
            // bilinear footprint. Scaling UVs alone wraps into the allocation padding.
            const uint32_t sampler = texSlot >= 160 ? texSlot - 160 + 18 : texSlot;
            const uint32_t addr = RegGet(regs, 0x3C000u + sampler * 12u);
            if ((src->width > texW && (addr & 7u) <= 1) ||
                (src->height > texH && ((addr >> 3) & 7u) <= 1)) {
                const bool srgb = (w4 & (1u << 11)) != 0;
                id<MTLTexture> image = src->ColorView(srgb);
                auto& al = aliasCache[RtKey(w2 << 8, texW, texH, srgb ? 1u : 0u)];
                if (!al.tex.tex || al.tex.tex.pixelFormat != image.pixelFormat) {
                    al.tex.tex = MakeTexture(image.pixelFormat, texW, texH, MTLTextureUsageShaderRead, MTLStorageModePrivate);
                    al.tex.width = texW;
                    al.tex.height = texH;
                    al.srcSeq = ~0ull;
                }
                if (al.tex.tex) {
                    if (al.srcSeq != src->writeSeq) {
                        CopyTexture(image, texW, texH, al.tex.tex, 0);
                        al.srcSeq = src->writeSeq;
                        al.tex.version++;
                        stAliasCopies++;
                    }
                    return &al.tex;
                }
            }
            // Clamp-to-edge can use the padded target directly.
            CachedTexture& v = src->asTex;
            v.tex = src->ColorView((w4 & (1u << 11)) != 0);
            v.width = texW;
            v.height = texH;
            v.su = float(texW) / float(src->width);
            v.sv = float(texH) / float(src->height);
            v.mu = (float(texW) - 0.5f) / float(src->width);
            v.mv = (float(texH) - 0.5f) / float(src->height);
            return &v;
        }
        // CPU blits write rows into RAM even when the guest descriptor
        // describes tiles. There may be no Metal target for these copies.
        auto ram = o.ramSurfaces_.find(w2 << 8);
        const bool cpuCopy = ram != o.ramSurfaces_.end() && ram->second.pitch == pitch &&
                             texW <= pitch && texH <= ram->second.height;
        if (cpuCopy || (src && src->pitch == pitch && src->width >= texW && src->height >= texH)) {
            physAddr = w2 << 8;
            tileMode = 0u;
            bankSwizzle = 0u;
            if (!cpuCopy) FlushRenderTarget(bus, physAddr);
        }
    }

    const uint32_t depth3d = TexDepth3D(regs, texSlot);
    const uint32_t w3 = RegGet(regs, base + 12), w5 = RegGet(regs, base + 20);
    const TextureView key{texW, texH, depth3d, pitch, tileMode, bankSwizzle, dataFmt, w4, w3, w5 & 0xFu};
    auto& texCache = uploads[physAddr];
    // Cheap content check: guest textures are often streamed in after first use, so a sampled hash
    // of the source bytes decides whether the cached upload is still valid.
    // The hash is dense enough to catch a single glyph written into a font cache page, so it is only
    // re-evaluated every few hundred draws per texture.
    if (auto hit = texCache.find(key); hit != texCache.end() && HashStillFresh(hit->second)) {
        return &hit->second;
    }
    uint64_t contentHash = 0;
    {
        uint32_t bytesPerPx4 = 16; // bytes per 4 pixels of a row
        if (const uint32_t eb = TexelBytes(dataFmt)) bytesPerPx4 = (dataFmt >= 49u && dataFmt <= 53u) ? eb / 4u : eb * 4u;
        uint64_t span = uint64_t(pitch) * texH * bytesPerPx4 / 4u;
        if (span && span <= (64u << 20)) {
            if (const uint8_t* p = bus.GetPhysPtr(physAddr, uint32_t(span))) {
                uint64_t h = 1469598103934665603ull;
                if (span <= (4u << 20)) { // up to the Menu's 2048x2048 8-bit glyph page
                    // Every byte counts: a title draws single glyphs into a text page it is already
                    // using, and a sampled hash can step over a thin glyph. (CRC instructions: about
                    // 0.1 ms per megabyte.)
                    h = Crc4(p, span, 0);
                    o.texHashBytes_ += span;
                } else {
                const uint32_t kSamples = uint32_t(std::min<uint64_t>(4096u, std::max<uint64_t>(2u, span / 8u)));
                uint64_t step = (span - 8) / (kSamples - 1);
                for (uint32_t i = 0; i < kSamples; i++) {
                    uint64_t v; std::memcpy(&v, p + i * step, 8);
                    h = (h ^ v) * 1099511628211ull;
                }
                }
                contentHash = h | 1u;
            }
        }
    }
    auto it = texCache.find(key);
    bool changed = false;
    if (it != texCache.end()) {
        if (contentHash == 0 || it->second.contentHash == contentHash) { it->second.lastHashDraw = o.drawsExecuted_; it->second.lastHashFrame = frameEpoch; return &it->second; }
        texCache.erase(it); // recorded draws keep the old texture alive until they have run
        o.texReuploads_++;
        changed = true;
    }

    o.texUploads_++;
    o.texUploadBytes_ += uint64_t(texW) * texH * 4u;
    static const bool s_texLogAll = debug::Value("gpu.tex.log") != nullptr;
    static uint32_t s_texLog = 0;
    if (s_texLog++ < 16 || s_texLogAll) {
        std::printf("[MTL3D-TEX] slot=%u addr=0x%08x %ux%u pitch=%u fmt=%u tile=%u swiz=%u w4=0x%08x %s hash=%016llx linear=%d depth=%d views=%zu\n",
                    texSlot, physAddr, texW, texH, pitch, dataFmt, tileMode, bankSwizzle, w4, changed ? "changed" : "new",
                    (unsigned long long)contentHash, int(linearCbBases && linearCbBases->count(w2 << 8)), int(depthBufs.count(physAddr)), texCache.size());
    }

    // The host layout the texels are converted to. A 3D texture's slices are laid out as an 8-bit atlas.
    const TexHost host = (depth3d != 0u && depth3d != 0x100u) ? TexHost::Rgba8 : TexHostFor(dataFmt, w4, float32Filter);
    const uint32_t tb = TexHostBytes(host);
    std::vector<uint8_t> rgba;
    if (depth3d == 0x100u) {
        // Cubemap: faces are array slices (+X -X +Y -Y +Z -Z); upload them side by side in one atlas.
        bool bc = (dataFmt >= 49u && dataFmt <= 53u);
        uint32_t elemW = bc ? std::max(pitch / 4u, (texW + 3u) / 4u) : std::max(pitch, texW);
        uint32_t elemH = bc ? (texH + 3u) / 4u : texH;
        uint32_t elemBytes = TexelBytes(dataFmt) ? TexelBytes(dataFmt) : 4u;
        uint32_t hAlign = (tileMode >= 4u) ? 16u : (tileMode >= 2u) ? 8u : 1u;
        uint32_t sliceBytes = elemW * ((elemH + hAlign - 1u) / hAlign * hAlign) * elemBytes;
        rgba.assign(size_t(texW) * 6u * texH * tb, 0xFFu);
        std::vector<uint8_t> face;
        for (uint32_t f = 0; f < 6u; f++) {
            // 2D macro-tiled slices rotate the pipe/bank swizzle by 2 per slice.
            uint32_t swz = (tileMode >= 4u) ? ((bankSwizzle + 2u * f) & 7u) : bankSwizzle;
            UntileTexture(bus, physAddr + sliceBytes * f, texW, texH, pitch, dataFmt, tileMode, swz, w4, host, face);
            if (face.size() < size_t(texW) * texH * tb) return &dummyTex;
            for (uint32_t y = 0; y < texH; y++)
                std::memcpy(&rgba[(size_t(y) * texW * 6u + size_t(f) * texW) * tb], &face[size_t(y) * texW * tb], texW * tb);
        }
        texW *= 6u;
    } else if (depth3d) {
        Untile3DToAtlasRgba8(bus, physAddr, texW, texH, depth3d, pitch, dataFmt, tileMode, rgba);
        texW *= depth3d; // atlas of slices
    } else {
        UntileTexture(bus, physAddr, texW, texH, pitch, dataFmt, tileMode, bankSwizzle, w4, host, rgba);
    }
    if (rgba.size() > kMaxTexBytes * (tb / 4u) || texW > 16384u || rgba.size() < size_t(texW) * texH * tb) return &dummyTex;

    // The guest's own mip chain (plain 2D textures). The chip is given one address for levels 1 and up
    // (word 3) and derives each level's place itself. The rule below was checked against the tables the
    // real GX2 library computes for 144 Splatoon textures (8-, 32-bit and block formats, tile modes 2
    // and 4):
    //  - a level's size is halved and then rounded up to a power of two (block formats: then /4);
    //  - macro-tiled (mode 4) levels narrower than the pitch alignment or shorter than 16 elements are
    //    micro-tiled (mode 2) instead;
    //  - pitch / height alignment: mode 4: max(32, 128 / bytes) x 16; mode 2: max(8, 32 / bytes) x 8;
    //  - each level starts at a multiple of max(512 * bytes, 2048) (mode 4) or 256 (mode 2);
    //  - the swizzle in the address's low three bits applies to macro-tiled levels only; for the others
    //    those bits are simply part of the address.
    // The same rule is applied to the other texel sizes (16, 64 and 128 bits); for those it is not checked.
    std::vector<std::vector<uint8_t>> mipRgba;
    {
        const uint32_t lastLevel = w5 & 0xFu;
        const uint32_t bpe = TexelBytes(dataFmt); // bytes per element (pixel or 4x4 block)
        const bool blocks = (dataFmt >= 49u && dataFmt <= 53u);
        if (lastLevel > 0 && w3 != 0 && bpe != 0 && depth3d == 0u && (tileMode == 2u || tileMode == 4u) &&
            (w4 >> 28) == 0u /* BASE_LEVEL */) {
            auto alignUp = [](uint32_t x, uint32_t a) { return (x + a - 1u) / a * a; };
            auto pow2 = [](uint32_t x) { uint32_t p = 1; while (p < x) p <<= 1; return p; };
            const uint32_t pa2 = MacroPitchAlignment(bpe), pa1 = std::max(8u, 32u / bpe);
            const uint32_t mipBase = (tileMode == 4u) ? ((w3 & ~7u) << 8) : (w3 << 8);
            const uint32_t mipSwizzle = (tileMode == 4u) ? (w3 & 7u) : 0u;
            uint32_t off = 0;
            const uint32_t baseW = texW, baseH = texH;
            for (uint32_t L = 1; L <= lastLevel; L++) {
                const uint32_t lw = std::max(1u, baseW >> L), lh = std::max(1u, baseH >> L);
                uint32_t ew = pow2(lw), eh = pow2(lh);
                if (blocks) { ew = (ew + 3u) / 4u; eh = (eh + 3u) / 4u; }
                const bool macro = (tileMode == 4u) && !(ew < pa2 || eh < 16u);
                const uint32_t pitchE = alignUp(ew, macro ? pa2 : pa1), heightE = alignUp(eh, macro ? 16u : 8u);
                off = alignUp(off, macro ? std::max(512u * bpe, 2048u) : 256u);
                const uint32_t addr = macro ? (mipBase + off) : (mipBase + (mipSwizzle << 8) + off);
                std::vector<uint8_t> lv;
                UntileTexture(bus, addr, lw, lh, blocks ? pitchE * 4u : pitchE, dataFmt, macro ? 4u : 2u, macro ? mipSwizzle : 0u, w4, host, lv);
                if (lv.size() < size_t(lw) * lh * tb) break;
                mipRgba.push_back(std::move(lv));
                off += pitchE * heightE * bpe;
                if (lw == 1u && lh == 1u) break;
            }
        }
    }

    const MTLPixelFormat pf8 = HostTexFormat(host, w4, dataFmt);
    CachedTexture ct{};
    ct.width = texW;
    ct.height = texH;
    ct.contentHash = contentHash;
    ct.lastHashDraw = o.drawsExecuted_; ct.lastHashFrame = frameEpoch;
    if (mipRgba.empty()) {
        ct.tex = MakeTexture(pf8, texW, texH, MTLTextureUsageShaderRead);
    } else {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf8 width:texW height:texH mipmapped:NO];
        d.mipmapLevelCount = 1u + mipRgba.size();
        d.usage = MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModeShared;
        ct.tex = [dev newTextureWithDescriptor:d];
    }
    if (!ct.tex) return &dummyTex;
    // A new texture is not referenced by any recorded work, so it can be filled right away.
    [ct.tex replaceRegion:MTLRegionMake2D(0, 0, texW, texH) mipmapLevel:0 withBytes:rgba.data() bytesPerRow:texW * tb];
    for (size_t i = 0; i < mipRgba.size(); i++) {
        const uint32_t lw = std::max(1u, texW >> (i + 1u)), lh = std::max(1u, texH >> (i + 1u));
        [ct.tex replaceRegion:MTLRegionMake2D(0, 0, lw, lh) mipmapLevel:i + 1u withBytes:mipRgba[i].data() bytesPerRow:lw * tb];
    }

    auto [ins, _] = texCache.emplace(key, ct);
    return &ins->second;
}

} // namespace host
