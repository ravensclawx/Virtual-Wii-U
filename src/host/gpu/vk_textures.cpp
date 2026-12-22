// Textures: guest texture memory to host images, render targets and depth buffers sampled directly, cube maps,
// 2D arrays, slice atlases and mip chains (from textures.mm at macos-final).
#include "host/gpu/vk_renderer_impl.h"

namespace host {

static constexpr VkImageUsageFlags kTexUsage = VK_IMAGE_USAGE_SAMPLED_BIT;

CachedTexture* Renderer::Impl::GetOrCreateArrayTexture(console::Bus& bus, uint32_t layers, uint32_t w2, uint32_t w3, uint32_t w4, uint32_t w5, uint32_t texW, uint32_t texH,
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
                al.tex.tex = MakeImage(VK_FORMAT_D32_SFLOAT, d0->width, d0->height, kTexUsage, layers, 1, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
                if (!al.tex.tex) { arrayCache.erase(akey ^ (1ull << 62)); return &dummyTex; }
                al.tex.width = d0->width; al.tex.height = d0->height; al.tex.isArray = true;
                al.srcSeq = ~0ull;
                // Layers never drawn read as the far plane.
                const VkClearDepthStencilValue far{1.0f, 0u};
                const VkImageSubresourceRange all{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, layers};
                vkCmdClearDepthStencilImage(Up(), al.tex.tex->image, VK_IMAGE_LAYOUT_GENERAL, &far, 1, &all);
                if (s_log++ < 16) std::printf("[VKR-ARRAY] depth array %08x %ux%u x%u\n", physAddr, texW, texH, layers);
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
                al.tex.tex = MakeImage(RtFormat(s0->fmtKind), texW, texH, kTexUsage, layers, 1, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
                if (!al.tex.tex) { arrayCache.erase(k); return &dummyTex; }
                al.tex.width = texW; al.tex.height = texH; al.tex.isArray = true;
                const VkClearColorValue zero{};
                const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
                vkCmdClearColorImage(Up(), al.tex.tex->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
                al.srcSeq = ~0ull;
                if (s_log++ < 16) std::printf("[VKR-ARRAY] target array %08x %ux%u x%u kind %u\n", w2 << 8, texW, texH, layers, s0->fmtKind);
            }
            if (al.srcSeq != ver) {
                for (uint32_t z = 0; z < layers; z++) {
                    auto zit = rtCache.find(RtKey(w2 << 8, texW, texH, z));
                    if (zit == rtCache.end() || !zit->second.resident || zit->second.fmtKind != s0->fmtKind) continue;
                    stSliceCopies++;
                    CopyImage(zit->second.color, texW, texH, al.tex.tex, 0, z);
                }
                al.srcSeq = ver;
                al.tex.version++;
            }
            return &al.tex;
        }
    }
    // Texture data in guest memory: one tiled image per layer, one after the other.
    const bool bc = (dataFmt >= 49u && dataFmt <= 53u);
    const bool mips = (w5 & 0xFu) != 0u;
    const VkFormat nativeBc = (bc && !mips) ? NativeBcFormat(dataFmt, w4, haveBc) : VK_FORMAT_UNDEFINED;
    const uint32_t elemW = bc ? std::max(pitch / 4u, (texW + 3u) / 4u) : std::max(pitch, texW);
    const uint32_t elemH = bc ? (texH + 3u) / 4u : texH;
    const uint32_t elemBytes = TexelBytes(dataFmt);
    const TexHost host = TexHostFor(dataFmt, w4, float32Filter);
    const uint32_t tb = TexHostBytes(host); // bytes of a converted texel
    constexpr size_t kMaxArrayBytes = 256u * 1024u * 1024u;
    const size_t arrayBytes = nativeBc != VK_FORMAT_UNDEFINED
        ? size_t(elemW) * elemH * elemBytes * layers
        : size_t(texW) * texH * tb * layers;
    if (elemBytes == 0 || arrayBytes > kMaxArrayBytes) {
        if (s_log++ < 16) std::printf("[VKR-ARRAY] not handled: %08x %ux%u x%u fmt %u tile %u\n", physAddr, texW, texH, layers, dataFmt, tileMode);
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
        if (part.size() >= size_t(texW) * rows * tb) {
            // Copied in command order: draws recorded before this point still see the old rows.
            UploadOrdered(cached.tex, part.data(), texW, rows, texW * tb, 0, 0, 0, y0);
            cached.version++;
            o.texUploads_++;
            o.texUploadBytes_ += uint64_t(texW) * rows * 4u;
            return &cached;
        }
        cached.shadow.clear(); // could not convert it: the whole texture below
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
    ImageRef t;
    if (nativeBc != VK_FORMAT_UNDEFINED) {
        const VkComponentMapping swz = GuestTexSwizzle(w4, dataFmt);
        t = MakeImage(nativeBc, texW, texH, kTexUsage, layers, 1, VK_IMAGE_VIEW_TYPE_2D_ARRAY, &swz);
        if (!t) return &dummyTex;
        const uint32_t bw = std::max<uint32_t>(1u, (texW + 3u) / 4u);
        const uint32_t bh = std::max<uint32_t>(1u, (texH + 3u) / 4u);
        if (FirstUse(1, dataFmt)) std::printf("[VKR-FEATURE] texture format %u native BC\n", dataFmt);
        std::vector<uint8_t> face;
        for (uint32_t f = 0; f < layers; f++) {
            const uint32_t s = (tileMode >= 4u) ? ((bankSwizzle + 2u * f) & 7u) : bankSwizzle;
            UntileBlocks(bus, physAddr + sliceBytes * f, texW, texH, pitch, elemBytes, tileMode, s, face);
            if (face.size() < size_t(bw) * bh * elemBytes) return &dummyTex;
            UploadNew(t, face.data(), texW, texH, bw * elemBytes, 0, f);
        }
    } else {
        const VkFormat pf8 = HostTexFormat(host, w4, dataFmt);
        uint32_t levels = 1;
        if (mips) while ((std::max(texW, texH) >> levels) != 0u) levels++;
        t = MakeImage(pf8, texW, texH, kTexUsage, layers, levels, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
        if (!t) return &dummyTex;
        std::vector<uint8_t> face;
        for (uint32_t f = 0; f < layers; f++) {
            // 2D macro-tiled slices rotate the pipe/bank swizzle by 2 per slice (as for cube faces).
            const uint32_t s = (tileMode >= 4u) ? ((bankSwizzle + 2u * f) & 7u) : bankSwizzle;
            UntileTexture(bus, physAddr + sliceBytes * f, texW, texH, pitch, dataFmt, tileMode, s, w4, host, face);
            if (face.size() < size_t(texW) * texH * tb) return &dummyTex;
            UploadNew(t, face.data(), texW, texH, texW * tb, 0, f);
        }
        // The smaller levels are filtered here from level 0, not read from the guest's own mip data
        // (the layout of an array's mip levels has not been checked against the real library yet).
        if (mips) GenerateMips(t);
    }
    if (s_log++ < 16) std::printf("[VKR-ARRAY] memory array %08x %ux%u x%u fmt %u tile %u%s\n", physAddr, texW, texH, layers, dataFmt, tileMode, mips ? " (mips filtered)" : "");
    cached.tex = t; cached.width = texW; cached.height = texH; cached.isArray = true; cached.contentHash = h;
    if (rowOrdered) cached.shadow.assign(p, p + span); else cached.shadow.clear();
    cached.version++;
    return &cached;
}

ImageRef Renderer::Impl::EnsureCube(CachedTexture* ct) {
    if (!ct || !ct->tex || ct->height == 0 || ct->width != ct->height * 6u) return nullptr;
    const uint32_t n = ct->height;
    if (!ct->cube) {
        uint32_t levels = 1;
        while ((n >> levels) != 0u) levels++;
        ct->cube = MakeImage(ct->tex->format, n, n, kTexUsage, 6, levels, VK_IMAGE_VIEW_TYPE_CUBE);
        ct->cubeVersion = ~0ull;
        if (!ct->cube) return nullptr;
    }
    if (ct->cubeVersion != ct->version) {
        for (uint32_t f = 0; f < 6u; f++) CopyImage(ct->tex, n, n, ct->cube, 0, f, 0, f * n);
        GenerateMips(ct->cube);
        ct->cubeVersion = ct->version;
    }
    return ct->cube;
}

bool Renderer::Impl::HashStillFresh(const CachedTexture& t) const {
    const uint64_t d = o.drawsExecuted_ - t.lastHashDraw;
    if (d < 256u) return true;
    if (t.lastHashFrame == ~0ull) return false; // invalidated by SURFACE_SYNC: re-check immediately
    // Static textures that have survived repeated checks without changing are re-verified on an
    // exponential frame backoff (1 -> 2 -> 4 -> 8 -> 16 -> 60 frames), while SURFACE_SYNC resets
    // unchangedStreak to 0 immediately for any CPU-modified texture or font glyph atlas.
    static constexpr uint64_t kFrameInterval[] = { 1, 2, 4, 8, 16, 32, 60 };
    const uint64_t interval = kFrameInterval[std::min<uint32_t>(t.unchangedStreak, 6u)];
    const uint64_t age = frameEpoch >= t.lastHashFrame ? (frameEpoch - t.lastHashFrame) : 0ull;
    if (age < interval) return (interval > 1u) || (d < 2048u);
    return false;
}

CachedTexture* Renderer::Impl::DepthAsTexture(uint32_t dbBase, uint32_t texW, uint32_t texH) {
    auto it = depthBufs.find(dbBase);
    if (it == depthBufs.end() || !it->second.tex) return nullptr;
    DepthBuffer& d = it->second;
    if (d.width < texW || d.height < texH) return nullptr;
    if (!d.asTex.tex || d.asTex.width != d.width || d.asTex.height != d.height) {
        d.asTex.tex = MakeImage(VK_FORMAT_D32_SFLOAT, d.width, d.height, kTexUsage);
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

ImageRef Renderer::Impl::ColorMipChain(RenderTarget& rt, uint32_t tile, uint32_t w3, uint32_t last, bool srgb) {
    if (!last || !w3 || (tile != 4 && tile != 2) || rt.fmtKind != 0) return nullptr;
    RenderTarget* levels[16] = {&rt};
    uint32_t count = 1, off = 0;
    auto pow2 = [](uint32_t n) { uint32_t p = 1; while (p < n) p *= 2; return p; };
    while (count <= last && count < 16u && (std::max(rt.width, rt.height) >> count)) {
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
    if (count == 1) return nullptr;
    const bool allocate = !rt.mipChain || rt.mipChain->levels != count;
    if (allocate) {
        rt.mipChain = MakeImage(VK_FORMAT_R8G8B8A8_UNORM, rt.width, rt.height, kTexUsage, 1, count);
        if (!rt.mipChain) return nullptr;
    }
    rt.mipChainSrgb = srgb;
    for (uint32_t i = 0; i < count; ++i) {
        if (!allocate && rt.mipWrites[i] == levels[i]->writeSeq) continue;
        CopyImage(levels[i]->color, std::max(1u, rt.width >> i), std::max(1u, rt.height >> i), rt.mipChain, 0, 0, i);
        rt.mipWrites[i] = levels[i]->writeSeq;
    }
    return rt.mipChain;
}

CachedTexture* Renderer::Impl::GetOrCreateTexture(console::Bus& bus, uint32_t texSlot, const console::RegFile& regs,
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
                al.tex.tex = MakeImage(RtFormat(s0->fmtKind), texW * d3, texH, kTexUsage);
                if (!al.tex.tex) { aliasCache.erase(akey); return &dummyTex; }
                al.tex.width = texW * d3; al.tex.height = texH;
                const VkClearColorValue zero{};
                const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(Up(), al.tex.tex->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
                al.srcSeq = ~0ull;
            }
            if (al.srcSeq != newest) {
                for (uint32_t z = 0; z < d3; z++) {
                    auto zit = rtCache.find(RtKey(w2 << 8, texW, texH, z));
                    if (zit == rtCache.end() || !zit->second.resident || zit->second.fmtKind != s0->fmtKind) continue;
                    stSliceCopies++;
                    CopyImage(zit->second.color, texW, texH, al.tex.tex, z * texW);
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
            ImageRef chain;
            if (dataFmt == 26 && !(w4 >> 28))
                chain = ColorMipChain(rit->second, tileMode, RegGet(regs, base + 12), RegGet(regs, base + 20) & 15u, srgb);
            rit->second.asTex.tex = chain ? chain : rit->second.color;
            rit->second.asTex.srgb = srgb;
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
                std::printf("[VKR-TEX] target %08x sampled as %ux%u pitch %u fmt %u: exact entry %s; latest %s %ux%u pitch %u kind %u resident %d\n",
                            w2 << 8, texW, texH, pitch, dataFmt, rit != rtCache.end() ? "found" : "none", src ? "is" : "none",
                            src ? src->width : 0, src ? src->height : 0, src ? src->pitch : 0, src ? unsigned(src->fmtKind) : 0, src ? int(src->resident) : 0);
        }
        if (src && src->pitch == pitch && src->resident && src->width >= texW && src->height >= texH) {
            // Repeat and mirrored repeat must wrap at the logical edge, including the
            // bilinear footprint. Scaling UVs alone wraps into the allocation padding.
            const uint32_t sampler = texSlot >= 160 ? texSlot - 160 + 18 : texSlot;
            const uint32_t addr = RegGet(regs, 0x3C000u + sampler * 12u);
            const bool srgb = (w4 & (1u << 11)) != 0;
            if ((src->width > texW && (addr & 7u) <= 1) ||
                (src->height > texH && ((addr >> 3) & 7u) <= 1)) {
                auto& al = aliasCache[RtKey(w2 << 8, texW, texH, srgb ? 1u : 0u)];
                if (!al.tex.tex || al.tex.tex->format != src->color->format) {
                    al.tex.tex = MakeImage(src->color->format, texW, texH, kTexUsage);
                    al.tex.width = texW;
                    al.tex.height = texH;
                    al.srcSeq = ~0ull;
                }
                if (al.tex.tex) {
                    al.tex.srgb = srgb;
                    if (al.srcSeq != src->writeSeq) {
                        CopyImage(src->color, texW, texH, al.tex.tex);
                        al.srcSeq = src->writeSeq;
                        al.tex.version++;
                        stAliasCopies++;
                    }
                    return &al.tex;
                }
            }
            // Clamp-to-edge can use the padded target directly.
            CachedTexture& v = src->asTex;
            v.tex = src->color;
            v.srgb = srgb;
            v.width = texW;
            v.height = texH;
            v.su = float(texW) / float(src->width);
            v.sv = float(texH) / float(src->height);
            v.mu = (float(texW) - 0.5f) / float(src->width);
            v.mv = (float(texH) - 0.5f) / float(src->height);
            return &v;
        }
        // CPU blits write rows into RAM even when the guest descriptor
        // describes tiles. There may be no host target for these copies.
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
    const uint32_t fslot = ((physAddr >> 8) ^ (texW * 31u) ^ (dataFmt * 131u) ^ (w4 >> 16)) & (kFastTexSlots - 1u);
    FastTexSlot& fs = fastTex[fslot];
    if (fs.epoch == texFastEpoch && fs.physAddr == physAddr && fs.key == key && fs.ptr && HashStillFresh(*fs.ptr)) {
        return fs.ptr;
    }
    auto& texCache = uploads[physAddr];
    // Cheap content check: guest textures are often streamed in after first use, so a sampled hash
    // of the source bytes decides whether the cached upload is still valid.
    // The hash is dense enough to catch a single glyph written into a font cache page, so it is only
    // re-evaluated periodically (and immediately after SURFACE_SYNC).
    if (auto hit = texCache.find(key); hit != texCache.end() && HashStillFresh(hit->second)) {
        fs = {physAddr, key, &hit->second, texFastEpoch};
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
                    // using, and a sampled hash can step over a thin glyph.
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
        if (contentHash == 0 || it->second.contentHash == contentHash) {
            it->second.lastHashDraw = o.drawsExecuted_;
            it->second.lastHashFrame = frameEpoch;
            if (it->second.unchangedStreak < 6u) it->second.unchangedStreak++;
            fs = {physAddr, key, &it->second, texFastEpoch};
            return &it->second;
        }
        texCache.erase(it); // recorded draws keep the old image alive until they have run
        texFastEpoch++;
        o.texReuploads_++;
        changed = true;
    }

    o.texUploads_++;
    o.texUploadBytes_ += uint64_t(texW) * texH * 4u;
    static const bool s_texLogAll = debug::Value("gpu.tex.log") != nullptr;
    static uint32_t s_texLog = 0;
    if (s_texLog++ < 16 || s_texLogAll) {
        std::printf("[VKR-TEX] slot=%u addr=0x%08x %ux%u pitch=%u fmt=%u tile=%u swiz=%u w4=0x%08x %s hash=%016llx linear=%d depth=%d views=%zu\n",
                    texSlot, physAddr, texW, texH, pitch, dataFmt, tileMode, bankSwizzle, w4, changed ? "changed" : "new",
                    (unsigned long long)contentHash, int(linearCbBases && linearCbBases->count(w2 << 8)), int(depthBufs.count(physAddr)), texCache.size());
    }

    // The host layout the texels are converted to. A 3D texture's slices are laid out as an 8-bit atlas.
    // Plain 2D BC1-BC5 textures upload directly in the host's block formats, with the guest's swizzle in the view.
    const VkFormat nativeBc = (depth3d == 0u) ? NativeBcFormat(dataFmt, w4, haveBc) : VK_FORMAT_UNDEFINED;
    const uint32_t bpe0 = TexelBytes(dataFmt);
    const TexHost host = (depth3d != 0u && depth3d != 0x100u) ? TexHost::Rgba8 : TexHostFor(dataFmt, w4, float32Filter);
    const uint32_t tb = TexHostBytes(host);
    std::vector<uint8_t> rgba;
    if (nativeBc != VK_FORMAT_UNDEFINED) {
        if (FirstUse(1, dataFmt)) std::printf("[VKR-FEATURE] texture format %u native BC\n", dataFmt);
        UntileBlocks(bus, physAddr, texW, texH, pitch, bpe0, tileMode, bankSwizzle, rgba);
        const uint32_t bw = std::max<uint32_t>(1u, (texW + 3u) / 4u), bh = std::max<uint32_t>(1u, (texH + 3u) / 4u);
        if (rgba.size() > kMaxTexBytes || texW > 16384u || rgba.size() < size_t(bw) * bh * bpe0) return &dummyTex;
    } else if (depth3d == 0x100u) {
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
    if (nativeBc == VK_FORMAT_UNDEFINED && (rgba.size() > kMaxTexBytes * (tb / 4u) || texW > 16384u || rgba.size() < size_t(texW) * texH * tb)) return &dummyTex;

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
                if (nativeBc != VK_FORMAT_UNDEFINED) {
                    const uint32_t lbw = std::max<uint32_t>(1u, (lw + 3u) / 4u), lbh = std::max<uint32_t>(1u, (lh + 3u) / 4u);
                    UntileBlocks(bus, addr, lw, lh, pitchE * 4u, bpe, macro ? 4u : 2u, macro ? mipSwizzle : 0u, lv);
                    if (lv.size() < size_t(lbw) * lbh * bpe) break;
                } else {
                    UntileTexture(bus, addr, lw, lh, blocks ? pitchE * 4u : pitchE, dataFmt, macro ? 4u : 2u, macro ? mipSwizzle : 0u, w4, host, lv);
                    if (lv.size() < size_t(lw) * lh * tb) break;
                }
                mipRgba.push_back(std::move(lv));
                off += pitchE * heightE * bpe;
                if (lw == 1u && lh == 1u) break;
            }
        }
    }

    const VkFormat pf8 = nativeBc != VK_FORMAT_UNDEFINED ? nativeBc : HostTexFormat(host, w4, dataFmt);
    CachedTexture ct{};
    ct.width = texW;
    ct.height = texH;
    ct.contentHash = contentHash;
    ct.lastHashDraw = o.drawsExecuted_; ct.lastHashFrame = frameEpoch;
    {
        const VkComponentMapping swz = GuestTexSwizzle(w4, dataFmt);
        ct.tex = MakeImage(pf8, texW, texH, kTexUsage, 1, 1u + uint32_t(mipRgba.size()), VK_IMAGE_VIEW_TYPE_2D,
                           nativeBc != VK_FORMAT_UNDEFINED ? &swz : nullptr);
    }
    if (!ct.tex) return &dummyTex;
    // A new image is not used by any recorded work: it is filled before the batch.
    if (nativeBc != VK_FORMAT_UNDEFINED) {
        const uint32_t bw0 = std::max<uint32_t>(1u, (texW + 3u) / 4u);
        UploadNew(ct.tex, rgba.data(), texW, texH, bw0 * bpe0);
        for (size_t i = 0; i < mipRgba.size(); i++) {
            const uint32_t lw = std::max(1u, texW >> (i + 1u)), lh = std::max(1u, texH >> (i + 1u));
            const uint32_t lbw = std::max<uint32_t>(1u, (lw + 3u) / 4u);
            UploadNew(ct.tex, mipRgba[i].data(), lw, lh, lbw * bpe0, uint32_t(i + 1u));
        }
    } else {
        UploadNew(ct.tex, rgba.data(), texW, texH, texW * tb);
        for (size_t i = 0; i < mipRgba.size(); i++) {
            const uint32_t lw = std::max(1u, texW >> (i + 1u)), lh = std::max(1u, texH >> (i + 1u));
            UploadNew(ct.tex, mipRgba[i].data(), lw, lh, lw * tb, uint32_t(i + 1u));
        }
    }

    auto [ins, _] = texCache.emplace(key, ct);
    return &ins->second;
}

} // namespace host
