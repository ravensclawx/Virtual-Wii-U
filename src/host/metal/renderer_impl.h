#pragma once
// Private to the Metal renderer's own files: the renderer's state (MetalRenderer::Impl) and what its
// parts share. Members are defined in renderer.mm, render_targets.mm, textures.mm, pipelines.mm, draw.mm
// and debug_dump.mm.
#import <Metal/Metal.h>
#import <dispatch/dispatch.h>
#include "debug/debug.h"
#include <atomic>
#include <arm_acle.h>
#include <mach/mach_time.h>
#include <list>
#include <map>
#include <mutex>
#include <unordered_set>
#include <string>
#include <string_view>
#import <QuartzCore/QuartzCore.h>
#include "host/metal/renderer.h"
#include "console/memory.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "host/metal/block_formats.h"
#include "host/metal/tiling.h"
#include "host/metal/vertex_fetch.h"

namespace host {
namespace metal_detail {

inline uint32_t RegGet(const console::RegFile& regs, uint32_t off) {
    return regs.get(off);
}

// SQ_TEX_RESOURCE_WORD4.FORCE_DEGAMMA requests an sRGB decode of RGB
// before filtering. Metal keeps alpha linear and applies this to every mip.
inline MTLPixelFormat TextureFormat8(uint32_t w4, uint32_t dataFmt) {
    if (TexSigned(w4, dataFmt)) return MTLPixelFormatRGBA8Snorm;
    return (w4 & (1u << 11)) ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
}

// The host pixel format of a converted texture (see TexHostFor).
inline MTLPixelFormat HostTexFormat(TexHost host, uint32_t w4, uint32_t dataFmt) {
    switch (host) {
    case TexHost::Rgba16Unorm: return MTLPixelFormatRGBA16Unorm;
    case TexHost::Rgba16Snorm: return MTLPixelFormatRGBA16Snorm;
    case TexHost::Rgba16Float: return MTLPixelFormatRGBA16Float;
    case TexHost::Rgba32Float: return MTLPixelFormatRGBA32Float;
    default: return TextureFormat8(w4, dataFmt);
    }
}

// DB_DEPTH_INFO.FORMAT with a stencil plane: 3 = 8_24, 5 = 8_24_FLOAT, 7 = X24_8_32_FLOAT.
static constexpr bool DepthFormatHasStencil(uint32_t dbDepthInfo) {
    const uint32_t f = dbDepthInfo & 7u;
    return f == 3u || f == 5u || f == 7u;
}

// 3D texture (SQ_TEX_RESOURCE dim == 2): number of slices; 0x100 for a cube map; 0x200 | layers for a 2D array; else 0.
static inline uint32_t TexDepth3D(const console::RegFile& regs, uint32_t texSlot) {
    uint32_t base = 0x38000u + texSlot * 7u * 4u;
    auto w0 = regs.find(base), w1 = regs.find(base + 4u);
    if (w0 == regs.end() || w1 == regs.end()) return 0u;
    if ((w0->second & 7u) == 3u) return 0x100u; // cubemap: six faces
    if ((w0->second & 7u) == 5u) return 0x200u | std::min<uint32_t>(((w1->second >> 13) & 0x1FFFu) + 1u, 255u); // 2D array: 0x200 | layers
    if ((w0->second & 7u) != 2u) return 0u;
    uint32_t d = ((w1->second >> 13) & 0x1FFFu) + 1u;
    return (d > 1u && d <= 64u) ? d : 0u;
}

// Render targets are keyed by (address, size): the same scratch memory is often reused at several
// sizes (blur / bloom chains), and each size is kept as its own GPU surface.
static inline uint64_t RtKey(uint32_t base, uint32_t w, uint32_t h, uint32_t slice = 0) {
    return (uint64_t(base) << 32) | (uint64_t(slice & 0x3Fu) << 26) | (uint64_t(w & 0x1FFFu) << 13) | uint64_t(h & 0x1FFFu);
}

// gpu.dump=N dumps N draws starting at draw gpu.dump.from, or -- with gpu.dump.vs=<hex> -- starting at the
// first draw (at or after FROM) that uses that vertex shader address.
// SIGUSR2 at any time: dump every render target and the next gpu.dump (default 500) draws.
// Debug files (rtdump/, vkdump/, psdump/, dbg_flags.txt, dbg_zequal.txt, psprobe.txt) all live in one folder:
// the one given with host::SetDebugDir, else dump.dir, else Virtual-Wii-U in the system's temporary folder.
const std::string& DebugDir();
std::string DebugPath(const std::string& name);    // the path of `name` in the debug folder
void MakeDebugDir(const char* sub);                // makes the folder `sub` of the debug folder
extern volatile std::sig_atomic_t g_dumpSignal;
void OnDumpSignal(int);
extern uint64_t g_dumpFrom;
extern uint32_t g_dumpN;
void DumpArm(uint64_t draw, uint32_t vsAddr, uint32_t cbBase);
static inline bool DumpActive(uint64_t draw) {
    return g_dumpN && draw >= g_dumpFrom && draw < g_dumpFrom + g_dumpN;
}
extern uint32_t g_dbgZEqual; // debugging aid, see <debug folder>/dbg_zequal.txt
// Debugging aid, read from <debug folder>/dbg_flags.txt at each SIGUSR2: "<flags hex> [target base hex]".
// Flags: 1 = no depth test or write, 2 = no face culling, 4 = no scissor. With a target base, only draws
// to that colour target are affected.
extern uint32_t g_dbgFlags, g_dbgFlagsBase;

static inline MTLPixelFormat RtPixelFormat(uint32_t fmtKind) {
    if (fmtKind == 4u) return MTLPixelFormatRG16Unorm;
    return fmtKind == 2u ? MTLPixelFormatRGBA32Uint : fmtKind == 3u ? MTLPixelFormatRGBA16Uint
         : fmtKind == 1u ? MTLPixelFormatRGBA16Float : MTLPixelFormatRGBA8Unorm;
}

struct CachedTexture {
    id<MTLTexture> tex = nil;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t contentHash = 0;
    uint64_t lastHashDraw = 0; // draw index of the last content check
    uint64_t lastHashFrame = ~0ull; // and the frame it was made in
    // Cubemaps: `tex` is the six faces side by side; `cube` is the real cube texture (with mips) built from it.
    id<MTLTexture> cube = nil;
    // Sampling a render target that is larger than the image in it: uv scale and upper clamp.
    float su = 1.0f, sv = 1.0f, mu = 1e30f, mv = 1e30f;
    uint64_t version = 0;            // bumped when `tex` is rewritten in place
    uint64_t cubeVersion = ~0ull;    // `version` the cube was built from
    bool isArray = false;            // `tex` is a 2D array texture (bound to the shader's array slots)
    // Row-ordered textures that are rewritten piecemeal (a glyph page): the guest bytes `tex` was made
    // from, so that a change is found exactly and only the rows that differ are converted again.
    std::vector<uint8_t> shadow;
};

struct RenderTarget {
    id<MTLTexture> color = nil;
    id<MTLTexture> depth = nil;
    id<MTLTexture> srgbColor = nil; // same storage, linear blending and encoded writes
    id<MTLTexture> ColorView(bool srgb) {
        if (!srgb || fmtKind != 0u) return color;
        if (!srgbColor) srgbColor = [color newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
        return srgbColor;
    }
    id<MTLTexture> srgbSelfCopy = nil;
    id<MTLTexture> selfCopy = nil; // snapshot handed out when a draw samples the target it renders to
    uint32_t cb0Base = 0;
    uint32_t pitch   = 0;
    uint32_t width   = 0;
    uint32_t height  = 0;
    uint32_t fmtKind = 0;    // 0=RGBA8, 1=RGBA16F (HDR)
    uint32_t slice = 0;      // slice of a 3D / array surface this target renders
    bool     sliced = false; // part of a thick-tiled 3D surface: never mirrored to guest RAM
    uint32_t guestFmt = 26;  // CB_COLOR_INFO format last rendered with (guest bytes per pixel on readback)
    bool     resident = false;
    bool     dirtyGpu = false;
    id<MTLTexture> mipChain = nil;
    uint64_t mipWrites[16]{};
    CachedTexture asTex{};    // this target's color texture, for direct sampling
    CachedTexture depthTex{}; // sampled copy of the depth buffer (created on demand)
    uint64_t depthTexSeq = ~0ull;
    uint64_t depthSeq = 0; // bumped on every depth write / clear
    uint64_t writeSeq = 0; // last GPU write order (newest alias of an address wins)
    // The samples of a target drawn to with multisampling. Every pass with samples ends by resolving them into
    // `color`, so whatever reads the target sees the finished picture; `msSeq` is the write they are good for
    // (a write that went to `color` alone leaves them behind, and they are filled from it at the next such pass).
    id<MTLTexture> msColor = nil;
    uint64_t msSeq = ~0ull;
};

// A guest depth buffer, identified by its address (DB_DEPTH_BASE). It is its own surface: the guest
// binds it with whichever colour target it likes, and can keep it across several colour targets.
struct DepthBuffer {
    id<MTLTexture> tex = nil;
    uint32_t width = 0, height = 0;
    uint64_t seq = 0;          // bumped on every depth write / clear
    bool stencil = false;      // `tex` has a stencil plane (Depth32Float_Stencil8), else it is Depth32Float
    CachedTexture asTex{};     // sampled copy (created on demand)
    uint64_t asTexSeq = ~0ull;
};

struct AliasTexture { CachedTexture tex{}; uint64_t srcSeq = ~0ull; id<MTLTexture> srcImage = nil; };

// Largest surface the chip addresses (13-bit width and height fields).
static constexpr uint32_t kMaxSurface = 8192u;

} // namespace metal_detail

using namespace metal_detail;

struct MetalRenderer::Impl {
    explicit Impl(MetalRenderer& owner) : o(owner) {}
    MetalRenderer& o;

    id<MTLDevice> dev = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLCommandBuffer> batch = nil;          // open command buffer (created on demand)
    id<MTLRenderCommandEncoder> enc = nil;     // open render pass, kept across consecutive draws to one target
    RenderTarget* encRt = nullptr;
    bool encSrgb = false;
    uint32_t encSamples = 1;
    uint64_t encLocs = 0; // the sample positions of the open pass (PA_SC_AA_SAMPLE_LOCS)
    id<MTLTexture> encDepth = nil; // depth texture attached to the open render pass
    id<MTLSamplerState> linearSampler = nil;
    id<MTLSamplerState> nearestSampler = nil;
    std::unordered_map<uint64_t, id<MTLSamplerState>> samplerCache;

    // Guest sampler state (SQ_TEX_SAMPLER_WORD0: CLAMP_X/Y, XY_MAG_FILTER, XY_MIN_FILTER) -> Metal sampler.
    id<MTLSamplerState> GuestSampler(const console::RegFile& regs, uint32_t base);
    id<MTLRenderPipelineState> blitPipe[5] = {}; // by destination format kind

    // Per-batch ring buffers: every draw of a batch gets its own slice, so draws can be recorded
    // back to back into one command buffer and committed together.
    static constexpr size_t kUboSlice = (256u + 16u * 1024u) * 16u; // worst-case bytes per stage per draw
    static constexpr size_t kUboRing  = 48u * 1024u * 1024u;
    static constexpr size_t kVboRing  = 64u * 1024u * 1024u;
    static constexpr size_t kIboRing  = 16u * 1024u * 1024u;
    static constexpr uint32_t kMaxBatchDraws = 2048u;
    // Converted vertex blocks of meshes whose guest bytes were the same on two draws running: the block is
    // kept in its own buffer and reused while the guest bytes still check out (every byte is checked on
    // every draw). Purely a host-side saving: what is drawn is the same converted data either way.
    struct MeshEntry {
        uint64_t hash = 0;
        id<MTLBuffer> buf = nil;
        size_t bytes = 0;
        std::list<uint64_t>::iterator position;
    };
    // Bound one-off candidates as well as resident meshes. Evict oldest
    // entries incrementally instead of scanning the map on every allocation.
    std::list<uint64_t> meshOrder;
    static constexpr size_t kMeshEntries = 65536;
    void EvictOldestMesh();
    std::unordered_map<uint64_t, MeshEntry> meshCache;
    size_t meshBytes = 0;
    static constexpr size_t kMeshCacheBytes = 768u * 1024u * 1024u;
    static constexpr size_t kMaxTexBytes = 32u * 1024u * 1024u;
    static constexpr uint32_t kInstanceBufferIndex = 29u; // vertex-stage buffer slot of per-instance attribute records
    id<MTLBuffer> uboVs = nil, uboPs = nil, vbo = nil, ibo = nil; // the staging set in use
    // Several staging sets: when one fills, its command buffer is committed without waiting and the next
    // set is taken. A set is reused only after the command buffer that last read from it has finished.
    struct RingSet { id<MTLBuffer> uboVs = nil, uboPs = nil, vbo = nil, ibo = nil; id<MTLCommandBuffer> last = nil; };
    static constexpr uint32_t kRingSets = 3;
    RingSet ringSets[kRingSets];
    uint32_t ringCur = 0;
    bool AllocRingSet(RingSet& r);
    // Staging set full: submit what is recorded and carry on in the next set without waiting for the GPU.
    void FlushStaging();
    size_t uboOff = 0, vboOff = 0, iboOff = 0;
    uint32_t batchDraws = 0;

    CachedTexture dummyTex{};
    id<MTLTexture> dummyCube = nil;
    id<MTLTexture> dummyArr = nil;
    std::unordered_map<uint64_t, AliasTexture> arrayCache; // 2D array textures, by address / size / source kind
    id<MTLSamplerState> atlasSampler = nil; // slot 15: cube maps (trilinear) and slice atlases
    // Keep the physical base separate so a color write drops all views in one lookup.
    using TextureView = std::array<uint32_t, 10>;
    std::map<uint32_t, std::map<TextureView, CachedTexture>> uploads;
    std::unordered_map<uint64_t, RenderTarget>  rtCache;
    std::unordered_map<uint64_t, AliasTexture>  aliasCache;
    std::unordered_map<uint32_t, DepthBuffer>   depthBufs;   // DB_DEPTH_BASE -> depth buffer
    // Shader objects and their immutable source strings live for the renderer's lifetime.
    // Distinct guest addresses and resource bindings can emit identical Metal code.
    std::unordered_map<std::string_view, id<MTLFunction>> sourceFuncs;
    std::unordered_map<const CompiledShader*, id<MTLFunction>> funcs;     // nil = failed to compile
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> pipeCache;   // nil = failed to link
    std::unordered_map<const CompiledShader*, id<MTLComputePipelineState>> soPipes;
    id<MTLBuffer> soRecords = nil;
    id<MTLBuffer> geoRing1 = nil, geoRing2 = nil, geoList = nil; // the geometry stage's two rings and its index list
    std::vector<uint32_t> soList; // vertices of the primitives a geometry program streams out
    id<MTLCommandQueue> soQueue = nil;
    CompiledShader soNoPs{};   // stands where a pixel shader would be: stream-out has none
    RenderTarget soNoRt{};     // likewise for the colour target
    std::unordered_map<uint32_t, RenderTarget> depthOnlyRts; // (width << 16 | height) -> colour stand-in for depth-only draws
    std::unordered_map<uint64_t, id<MTLDepthStencilState>> depthStates;
    id<MTLBuffer> depthStage = nil; // see CopyDepthPlane
    bool float32Filter = false;     // the host filters 32-bit float textures
    uint64_t writeSeq = 0;

    // ---- command recording -------------------------------------------------------------------
    id<MTLCommandBuffer> Batch();
    // Per-interval pass statistics (gpu.stats): what forces render passes to be split.
    double stWaitSecs = 0, stGpuSecs = 0, stKernSecs = 0; uint64_t stWaits = 0;
    uint64_t stPasses = 0, stCopies = 0, stSelfCopies = 0, stMips = 0, stDraws = 0, stDepthCopies = 0, stSliceCopies = 0, stAliasCopies = 0, stRtSwitch = 0;
    // gpu.profile: every pass goes in its own command buffer so its GPU time can be attributed.
    struct ProfEntry { double secs = 0; uint64_t passes = 0, draws = 0; };
    std::mutex profMu;
    std::unordered_map<std::string, ProfEntry> prof;
    bool profOn = debug::Value("gpu.profile") != nullptr;
    char profKey[96] = "";
    uint64_t profDraws = 0;
    void EndEncoder();
    void ProfReport();
    void Flush(int reason);

    id<MTLTexture> MakeTexture(MTLPixelFormat fmt, uint32_t w, uint32_t h, MTLTextureUsage usage,
                               MTLStorageMode storage = MTLStorageModeShared);

    id<MTLTexture> MakeArrayTexture(MTLPixelFormat fmt, uint32_t w, uint32_t h, uint32_t layers, MTLTextureUsage usage,
                                    MTLStorageMode storage, bool mips = false);
    void CopyToSlice(id<MTLTexture> src, uint32_t w, uint32_t h, id<MTLTexture> dst, uint32_t slice);
    // Copies the depth plane of a depth buffer into a slice of a Depth32Float texture.
    void CopyDepthPlane(id<MTLTexture> src, uint32_t w, uint32_t h, id<MTLTexture> dst, uint32_t slice);

    // 2D array texture (SQ_TEX_RESOURCE dim 5). Its layers are slices of one surface: depth-buffer slices
    // (shadow cascades), colour-target slices drawn one at a time, or plain texture data in guest memory.
    CachedTexture* GetOrCreateArrayTexture(console::Bus& bus, uint32_t layers, uint32_t w2, uint32_t w3, uint32_t w4, uint32_t w5, uint32_t texW, uint32_t texH,
                                           uint32_t pitch, uint32_t tileMode, uint32_t dataFmt, uint32_t physAddr, uint32_t bankSwizzle,
                                           const std::unordered_set<uint32_t>* linearCbBases);

    // Build (or refresh) the cube texture of a six-face atlas, with a full mip chain: the guest picks blurrier
    // levels for rough surfaces, so sampling level 0 only makes everything mirror-shiny.
    // The mips are box-filtered from level 0 here rather than read from the guest's own mip chain.
    id<MTLTexture> EnsureCube(CachedTexture* ct);

    void CopyTexture(id<MTLTexture> src, uint32_t w, uint32_t h, id<MTLTexture> dst, uint32_t dstX);

    // Draw `src` (its top-left srcW x srcH region) over the whole of `dst`.
    // With dstW and dstH: over the top-left dstW x dstH of `dst` only, the rest of it kept.
    void ScaledCopy(id<MTLTexture> src, uint32_t srcW, uint32_t srcH, id<MTLTexture> dst, uint32_t dstKind, bool nearest,
                    uint32_t dstW = 0, uint32_t dstH = 0);

    // Clears the depth plane (clearDepth), the stencil plane (stencil >= 0) or both; the other is kept.
    void ClearDepthTex(id<MTLTexture> tex, float depth, int stencil = -1, bool clearDepth = true);
    void ClearDepth(RenderTarget& rt, float depth);

    // ---- multisampling (see RenderTarget::msColor) ---------------------------------------------
    // The samples of a depth texture, by that texture; resolved into it (sample 0) at the end of each pass. `fresh`
    // is false after a draw without multisampling has written the texture alone.
    struct MsDepth { id<MTLTexture> tex = nil; bool fresh = false; };
    std::unordered_map<const void*, MsDepth> msDepths;
    id<MTLLibrary> blitLib = nil;
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> msFillPipes; // (samples << 8) | pixel format kind, 0x80 = depth
    uint32_t HostSamples(uint32_t wanted);      // the most the host can do, up to `wanted`
    id<MTLTexture> MakeSampleTexture(MTLPixelFormat fmt, uint32_t w, uint32_t h, uint32_t samples);
    // Copies a plain texture into every sample of `ms` (colour by format kind, or depth).
    bool FillSamples(id<MTLTexture> src, id<MTLTexture> ms, uint32_t fmtKind, bool depth);
    bool PrepareSamples(RenderTarget& rt, id<MTLTexture> depth, uint32_t samples); // both textures made and up to date
    // The depth buffer at a guest address, at least w x h (it grows, keeping its contents, when a larger
    // colour target is bound with it), with a stencil plane when the guest's format has one.
    DepthBuffer* GetDepthBuffer(uint32_t dbBase, uint32_t w, uint32_t h, bool stencil);

    // Read a render target's color texture back (GPU texel layout). Pending work must be flushed first.
    void ReadColor(const RenderTarget& rt, std::vector<uint8_t>& out);

    // ---- setup -------------------------------------------------------------------------------
    bool Init();

    // ---- render targets ----------------------------------------------------------------------
    RenderTarget* LatestRt(uint32_t base);

    RenderTarget* GetOrCreateRenderTarget(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch,
                                          uint32_t cb0Format = 26u, uint32_t slice = 0);

    // A draw with colour writes off renders into the depth surface alone, and that surface can be larger
    // than (or unrelated to) whatever colour target is still bound: a shadow map drawn while the screen
    // target is bound. Metal wants a colour attachment of the pass's size, so such draws get a scratch one
    // of the depth surface's size that is never written (write mask 0) and never read.
    RenderTarget* DepthOnlyTarget(uint32_t width, uint32_t height);

    // Scanout and frame submission share the same fence. On this serial queue
    // the latest command buffer covers all earlier readers of the current set.
    bool Submit();
    // The command buffer committed last without waiting. The queue is serial: once it has completed,
    // so has everything committed before it.
    id<MTLCommandBuffer> lastCommitted = nil;
    id<MTLTexture> ScanoutTexture(uint32_t cb0Base);

    // Compression results still only on the GPU (see ExecuteDraw), oldest first.
    struct IntWrite {
        id<MTLTexture> color = nil;
        uint32_t fmtKind = 0, width = 0, height = 0, pitch = 0, tileMode = 0, base = 0, swizzle = 0, span = 0;
    };
    std::vector<IntWrite> intWrites;
    // The queued results are complete once the command buffer holding their draws has run. It is
    // committed as soon as a draw to another kind of target follows, so the host GPU starts on it while
    // the rest of the frame is still being recorded, and the copy later waits for that buffer only.
    bool intKick = false;                 // draws to compression targets recorded but not yet committed
    void KickIntWrites();
    uint32_t intLo = 0xFFFFFFFFu;
    uint64_t intHi = 0;

    // Copies every queued compression result into guest memory. Called before anything can read it:
    // a draw that samples that memory, a CPU-visible completion (event, idle ring), a surface readback.
    void ResolveIntWrites(console::Bus& bus);

    void FlushRenderTarget(console::Bus& bus, uint32_t cb0Base);
    bool ReadRenderTargetRgba8(uint32_t cb0Base, uint32_t w, uint32_t h, std::vector<uint8_t>& out);

    static void WritePpm(const char* path, const RenderTarget& rt, const std::vector<uint8_t>& px);

    // Debug: write every resident render target to <debug folder>/rtdump/d<draw>_<base>_<w>x<h>_w<seq>.ppm (RGB, alpha dropped).
    void DumpAllRenderTargets(uint64_t tag);

    bool GpuClear(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, bool srgb, const float rgba[4]);

    bool GpuClearDepth(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, float depth, uint32_t dbBase,
                       bool dbStencil, int stencil, bool clearDepth);

    // A depth buffer bound as a texture (depth of field, soft particles): hand out a sampled copy,
    // refreshed when the depth has changed.
    // Guest memory behind an uploaded texture is compared (by hash) with what was uploaded, but not at
    // every draw: again after 256 draws, and within one frame only after 2048.
    uint64_t frameEpoch = 0;
    bool HashStillFresh(const CachedTexture& t) const;

    CachedTexture* DepthAsTexture(uint32_t dbBase, uint32_t texW, uint32_t texH);

    bool GpuBlit(uint32_t dstBase, uint32_t dstW, uint32_t dstH, uint32_t dstPitch, uint32_t dstFormat, uint32_t srcBase, uint32_t srcW, uint32_t srcH,
                 bool resolve);

    // ---- textures ----------------------------------------------------------------------------
    // A tiled RGBA8 resource can have its mip levels rendered as separate color targets.
    // Snapshot their logical regions in command order, excluding power-of-two tile padding.
    id<MTLTexture> ColorMipChain(RenderTarget& rt, uint32_t tile, uint32_t w3, uint32_t last, bool srgb);

    CachedTexture* GetOrCreateTexture(console::Bus& bus, uint32_t texSlot, const console::RegFile& regs,
                                      const std::unordered_set<uint32_t>* linearCbBases);

    // ---- pipelines ---------------------------------------------------------------------------
    // Host-only work between two points where no renderer state is in flux (see MetalRenderer::slowWork_).
    struct SlowWork {
        Impl& i; const bool on;
        explicit SlowWork(Impl& x, bool allow = true) : i(x), on(allow && x.o.slowWork_ && x.intWrites.empty()) { if (on) i.o.slowWork_(true); }
        ~SlowWork() { if (on) i.o.slowWork_(false); }
    };
    // Only immutable shader data and the device are shared with compilation workers.
    id<MTLFunction> CompileFunction(const CompiledShader& cs);

    void CacheFunction(const CompiledShader& cs, id<MTLFunction> fn);

    id<MTLFunction> Function(const CompiledShader& cs);

    // blendOn / blendCtrl: the target's bit of CB_COLOR_CONTROL.TARGET_BLEND_ENABLE and its blend control
    // word. stencilFormat: the pass's depth attachment has a stencil plane. noYield: do not hand the
    // registers to the guest while building (the draw is already being recorded).
    id<MTLRenderPipelineState> GetOrCreatePipeline(const CompiledShader& vs, const CompiledShader& ps,
                                                   bool blendOn, uint32_t blendCtrl, uint32_t fmtKind, bool srgb,
                                                   uint32_t targetMask, bool stencilFormat, bool noYield = false,
                                                   uint32_t samples = 1, bool alphaToMask = false);

    id<MTLComputePipelineState> GetOrCreateSoPipeline(const CompiledShader& vs);

    // refMaskFront / refMaskBack: DB_STENCILREFMASK and DB_STENCILREFMASK_BF. hasStencil: the attachment has
    // a stencil plane (without one the stencil test is off, as on the chip with a format that has none).
    id<MTLDepthStencilState> DepthState(uint32_t dbDepthCtrl, bool hasStencil, uint32_t refMaskFront, uint32_t refMaskBack);

    bool ExecuteDraw(console::Bus& bus, const R700DrawState& s);
};

} // namespace host
