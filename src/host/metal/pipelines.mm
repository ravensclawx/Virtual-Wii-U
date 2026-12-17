#include "debug/debug.h"
#include "host/metal/renderer_impl.h"

namespace host {

// CB_BLENDn_CONTROL blend factors. 13, 14, 19 and 20 take the constant colour of CB_BLEND_RED..ALPHA
// (0x28414..0x28420), which the draw hands to the host as its blend colour.
static MTLBlendFactor MapBlendFactor(uint32_t f) {
    switch (f & 0x1Fu) {
    case 0:  return MTLBlendFactorZero;
    case 1:  return MTLBlendFactorOne;
    case 2:  return MTLBlendFactorSourceColor;
    case 3:  return MTLBlendFactorOneMinusSourceColor;
    case 4:  return MTLBlendFactorSourceAlpha;
    case 5:  return MTLBlendFactorOneMinusSourceAlpha;
    case 6:  return MTLBlendFactorDestinationAlpha;
    case 7:  return MTLBlendFactorOneMinusDestinationAlpha;
    case 8:  return MTLBlendFactorDestinationColor;
    case 9:  return MTLBlendFactorOneMinusDestinationColor;
    case 10: return MTLBlendFactorSourceAlphaSaturated;
    // 11 BOTH_SRC_ALPHA, 12 BOTH_INV_SRC_ALPHA. ASSUMPTION: taken as source alpha and its complement for
    // the factor they are written in (their old meaning also sets the other factor); not seen in use.
    case 11: return MTLBlendFactorSourceAlpha;
    case 12: return MTLBlendFactorOneMinusSourceAlpha;
    case 13: return MTLBlendFactorBlendColor;
    case 14: return MTLBlendFactorOneMinusBlendColor;
    case 19: return MTLBlendFactorBlendAlpha;
    case 20: return MTLBlendFactorOneMinusBlendAlpha;
    // The pixel shader's second colour output (export 1): the program is then translated with one.
    case 15: return MTLBlendFactorSource1Color;
    case 16: return MTLBlendFactorOneMinusSource1Color;
    case 17: return MTLBlendFactorSource1Alpha;
    case 18: return MTLBlendFactorOneMinusSource1Alpha;
    default:
        if (FirstUse(3, 32u + (f & 0x1Fu)))
            std::printf("[MTL3D] blend factor %u is not known: taken as ONE\n", f & 0x1Fu);
        return MTLBlendFactorOne;
    }
}

static MTLBlendOperation MapBlendOp(uint32_t op) {
    switch (op & 7u) {
    case 0: return MTLBlendOperationAdd;
    case 1: return MTLBlendOperationSubtract;
    case 2: return MTLBlendOperationMin;
    case 3: return MTLBlendOperationMax;
    case 4: return MTLBlendOperationReverseSubtract;
    default: return MTLBlendOperationAdd;
    }
}
id<MTLFunction> MetalRenderer::Impl::CompileFunction(const CompiledShader& cs) {
    const bool isVs = (cs.stage == ShaderStage::Vertex);
    MTLCompileOptions* opts = [MTLCompileOptions new];
    // Integer values travel through float registers as raw bit patterns (often NaNs): no fast-math assumptions.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
    opts.preserveInvariance = YES; // honour [[invariant]] on the vertex position (see the VsOut declaration)
    NSError* err = nil;
    const CFTimeInterval hc0 = CACurrentMediaTime();
    // Testing: gpu.shader.salt=text makes every source new to the host's shader cache (as on a
    // first run) without touching that cache's files.
    static const char* s_salt = debug::Value("gpu.shader.salt");
    id<MTLLibrary> lib = [dev newLibraryWithSource:(s_salt ? @((std::string("// ") + s_salt + "\n" + cs.source).c_str()) : @(cs.source.c_str()))
                                           options:opts error:&err];
    {
        static const bool s_hitch = debug::Value("hitch") != nullptr;
        if (s_hitch) std::printf("[HITCH] %s shader compile %.1f ms\n", isVs ? "vertex" : "pixel", (CACurrentMediaTime() - hc0) * 1e3);
    }
    id<MTLFunction> fn = lib ? [lib newFunctionWithName:(isVs ? @"vmain" : @"pmain")] : nil;
    if (!fn) {
        static std::atomic<uint32_t> s_errLog = 0;
        if (s_errLog++ < 12) {
            std::fprintf(stderr, "[R700-SHADER] Metal compile error (%s): %s\n", isVs ? "VS" : "PS",
                         err ? err.localizedDescription.UTF8String : "entry point not found");
        }
    }
    return fn;
}

void MetalRenderer::Impl::CacheFunction(const CompiledShader& cs, id<MTLFunction> fn) {
    sourceFuncs.emplace(cs.source, fn);
    funcs.emplace(&cs, fn);
}

id<MTLFunction> MetalRenderer::Impl::Function(const CompiledShader& cs) {
    auto it = funcs.find(&cs);
    if (it != funcs.end()) return it->second;
    if (auto same = sourceFuncs.find(cs.source); same != sourceFuncs.end()) {
        funcs.emplace(&cs, same->second);
        return same->second;
    }
    auto fn = CompileFunction(cs);
    CacheFunction(cs, fn);
    return fn;
}

id<MTLRenderPipelineState> MetalRenderer::Impl::GetOrCreatePipeline(const CompiledShader& vs, const CompiledShader& ps,
                                               bool blendOn, uint32_t blendCtrl, uint32_t fmtKind, bool srgb,
                                               uint32_t targetMask, bool stencilFormat, bool noYield, uint32_t samples, bool alphaToMask) {
    // A blend word of 0 with blending on is ZERO/ZERO (writes zeros): the Mii face textures clear their alpha this way.
    const uint32_t cbBlend0Ctrl = blendCtrl;
    bool blendEn = blendOn && !IntegerTarget(fmtKind); // integer targets do not blend
    uint64_t blendKey = blendEn ? (1ull | (uint64_t(cbBlend0Ctrl) << 1)) : 0ull; // bit 0 keeps 'on, word 0' distinct from 'off'
    uint64_t key = reinterpret_cast<uintptr_t>(&vs) ^ (reinterpret_cast<uintptr_t>(&ps) * 1315423911ull) ^
                   (blendKey * 2654435761ull) ^ (uint64_t(fmtKind + (srgb ? 8u : 0u)) * 0x9E3779B97F4A7C15ull) ^
                   (uint64_t(targetMask ^ 0xFu) * 0xC2B2AE3D27D4EB4Full) ^ (stencilFormat ? 0x94D049BB133111EBull : 0ull) ^
                   ((uint64_t(samples - 1u) * 2u + (alphaToMask ? 1u : 0u)) * 0xD6E8FEB86659FD93ull);
    auto it = pipeCache.find(key);
    if (it != pipeCache.end()) return it->second;

    SlowWork slow(*this, !noYield);
    id<MTLRenderPipelineState> pipe = nil;
    __block id<MTLFunction> vfn = nil;
    __block id<MTLFunction> pfn = nil;
    if (!funcs.count(&vs) && !funcs.count(&ps) &&
        !sourceFuncs.count(vs.source) && !sourceFuncs.count(ps.source)) {
        // Join before publishing either cache entry or submitting this draw.
        dispatch_apply(2, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t stage) {
            @autoreleasepool {
                if (stage == 0) vfn = CompileFunction(vs);
                else pfn = CompileFunction(ps);
            }
        });
        CacheFunction(vs, vfn);
        CacheFunction(ps, pfn);
    } else {
        vfn = Function(vs);
        pfn = Function(ps);
    }
    if (vfn && pfn) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vfn;
        pd.fragmentFunction = pfn;
        // The depth attachment of the pass this pipeline draws in: with or without a stencil plane.
        pd.depthAttachmentPixelFormat = stencilFormat ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth32Float;
        if (stencilFormat) pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;

        pd.rasterSampleCount = samples;
        pd.alphaToCoverageEnabled = alphaToMask ? YES : NO;
        MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[0];
        ca.pixelFormat = srgb ? MTLPixelFormatRGBA8Unorm_sRGB : RtPixelFormat(fmtKind);
        ca.blendingEnabled = blendEn ? YES : NO;
        ca.sourceRGBBlendFactor      = MapBlendFactor(cbBlend0Ctrl & 0x1Fu);
        ca.rgbBlendOperation         = MapBlendOp((cbBlend0Ctrl >> 5) & 7u);
        ca.destinationRGBBlendFactor = MapBlendFactor((cbBlend0Ctrl >> 8) & 0x1Fu);
        // CB_TARGET_MASK for this target: R, G, B, A enables.
        ca.writeMask = ((targetMask & 1u) ? MTLColorWriteMaskRed : 0) | ((targetMask & 2u) ? MTLColorWriteMaskGreen : 0) |
                       ((targetMask & 4u) ? MTLColorWriteMaskBlue : 0) | ((targetMask & 8u) ? MTLColorWriteMaskAlpha : 0);
        bool sepAlpha = ((cbBlend0Ctrl >> 29) & 1u) != 0;
        ca.sourceAlphaBlendFactor      = sepAlpha ? MapBlendFactor((cbBlend0Ctrl >> 16) & 0x1Fu) : ca.sourceRGBBlendFactor;
        ca.alphaBlendOperation         = sepAlpha ? MapBlendOp((cbBlend0Ctrl >> 21) & 7u)        : ca.rgbBlendOperation;
        ca.destinationAlphaBlendFactor = sepAlpha ? MapBlendFactor((cbBlend0Ctrl >> 24) & 0x1Fu) : ca.destinationRGBBlendFactor;

        // Vertex buffer 0: interleaved float4 per attribute (packed on the CPU from the guest formats).
        uint32_t nAttribs = uint32_t(std::min<size_t>(vs.attribs.size(), 16u));
        if (nAttribs) {
            MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
            bool anyInst = false;
            for (uint32_t i = 0; i < nAttribs; i++) {
                vd.attributes[i].format = MTLVertexFormatFloat4;
                vd.attributes[i].offset = i * 16u;
                vd.attributes[i].bufferIndex = vs.attribs[i].perInstance ? kInstanceBufferIndex : 0;
                anyInst |= vs.attribs[i].perInstance;
            }
            vd.layouts[0].stride = nAttribs * 16u;
            vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
            if (anyInst) { // per-instance attributes: same record layout, one record per instance
                vd.layouts[kInstanceBufferIndex].stride = nAttribs * 16u;
                vd.layouts[kInstanceBufferIndex].stepFunction = MTLVertexStepFunctionPerInstance;
                vd.layouts[kInstanceBufferIndex].stepRate = 1;
            }
            pd.vertexDescriptor = vd;
        }

        NSError* err = nil;
        const CFTimeInterval hp0 = CACurrentMediaTime();
        pipe = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        {
            static const bool s_hitch = debug::Value("hitch") != nullptr;
            if (s_hitch) std::printf("[HITCH] pipeline build %.1f ms\n", (CACurrentMediaTime() - hp0) * 1e3);
        }
        if (!pipe) {
            static uint32_t s_errLog = 0;
            if (s_errLog++ < 12) std::fprintf(stderr, "[MTL3D] pipeline error: %s\n", err.localizedDescription.UTF8String);
        }
    }
    pipeCache.emplace(key, pipe);
    return pipe;
}

id<MTLComputePipelineState> MetalRenderer::Impl::GetOrCreateSoPipeline(const CompiledShader& vs) {
    auto it = soPipes.find(&vs);
    if (it != soPipes.end()) return it->second;
    SlowWork slow(*this);
    id<MTLFunction> fn = Function(vs);
    if (!fn) return nil;
    NSError* err = nil;
    id<MTLComputePipelineState> pipe = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pipe) std::fprintf(stderr, "[MTL3D] stream-out pipeline error: %s\n", err.localizedDescription.UTF8String);
    soPipes.emplace(&vs, pipe);
    return pipe;
}

id<MTLDepthStencilState> MetalRenderer::Impl::DepthState(uint32_t dbDepthCtrl, bool hasStencil, uint32_t refMaskFront, uint32_t refMaskBack) {
    // DB_DEPTH_CONTROL: bit 0 = stencil enable, bit 1 = depth test enable, bit 2 = depth write enable,
    // bits 4..6 = depth compare function, bit 7 = back faces have their own stencil settings,
    // bits 8..10 stencil function, 11..13 operation when the stencil test fails, 14..16 when both tests
    // pass, 17..19 when the depth test fails; bits 20..31 the same four fields for back faces.
    // DB_STENCILREFMASK (front) / _BF (back): reference value in bits 0..7 (set per draw, not part of this
    // state), compare mask in 8..15, write mask in 16..23.
    // The chip and Metal number the compare functions alike (never, less, equal, lequal, greater, notequal,
    // gequal, always) and the stencil operations alike (keep, zero, replace, increment and decrement
    // clamped, invert, increment and decrement wrapping).
    const bool stencil = hasStencil && (dbDepthCtrl & 1u) != 0u;
    const bool twoSided = stencil && (dbDepthCtrl & 0x80u) != 0u;
    const uint64_t key = stencil
        ? (uint64_t(twoSided ? dbDepthCtrl : (dbDepthCtrl & 0x000FFFFFu)) | (uint64_t((refMaskFront >> 8) & 0xFFFFu) << 32) |
           (uint64_t(twoSided ? ((refMaskBack >> 8) & 0xFFFFu) : 0u) << 48))
        : uint64_t(dbDepthCtrl & 0x76u);
    auto it = depthStates.find(key);
    if (it != depthStates.end()) return it->second;
    const bool test = ((dbDepthCtrl >> 1) & 1u) != 0;
    MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = test ? MTLCompareFunction((dbDepthCtrl >> 4) & 7u) : MTLCompareFunctionAlways;
    dd.depthWriteEnabled = (test && ((dbDepthCtrl >> 2) & 1u)) ? YES : NO; // no depth writes without the test
    if (stencil) {
        auto face = [](uint32_t fields, uint32_t refMask) {
            MTLStencilDescriptor* sd = [MTLStencilDescriptor new];
            sd.stencilCompareFunction    = MTLCompareFunction(fields & 7u);
            sd.stencilFailureOperation   = MTLStencilOperation((fields >> 3) & 7u);
            sd.depthStencilPassOperation = MTLStencilOperation((fields >> 6) & 7u);
            sd.depthFailureOperation     = MTLStencilOperation((fields >> 9) & 7u);
            sd.readMask  = (refMask >> 8) & 0xFFu;
            sd.writeMask = (refMask >> 16) & 0xFFu;
            return sd;
        };
        dd.frontFaceStencil = face(dbDepthCtrl >> 8, refMaskFront);
        dd.backFaceStencil  = twoSided ? face(dbDepthCtrl >> 20, refMaskBack) : face(dbDepthCtrl >> 8, refMaskFront);
    }
    id<MTLDepthStencilState> st = [dev newDepthStencilStateWithDescriptor:dd];
    depthStates.emplace(key, st);
    return st;
}

} // namespace host
