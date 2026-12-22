#pragma once
// Private to the Vulkan renderer's own files: the renderer's state (Renderer::Impl) and what its parts share.
// Members are defined in vk_renderer.cpp, vk_targets.cpp, vk_textures.cpp, vk_pipelines.cpp, vk_draw.cpp and
// vk_debug.cpp. Ported from the Metal renderer (tag macos-final, src/host/metal); the structure is the same.
//
// How the host GPU is driven:
//  - Work is recorded into one command buffer (the batch) and submitted when something needs its results (a
//    readback, the scan-out) or the staging rings fill; a timeline semaphore numbers the submissions, so "has
//    the GPU done batch n" is one comparison.
//  - Images stay in VK_IMAGE_LAYOUT_GENERAL for their whole life. Between steps that may depend on each other (a
//    render pass, a copy, a clear) one global memory barrier is recorded; draws inside one pass need none.
//  - Images and buffers are reference counted (ImageRef, BufferRef). When the last reference goes, the object is
//    kept until the GPU has finished the batch being recorded, then destroyed (Retire / Collect): what Metal's
//    command buffers did by retaining what they use.
//  - New images are made ready (layout, first contents) in a second command buffer that runs before the batch,
//    so an upload of a texture nothing has used yet does not split the render pass being recorded.
#include "debug/switches.h"
#include "host/gpu/renderer.h"
#include "host/gpu/vk_context.h"
#include "host/gpu/block_formats.h"
#include "host/gpu/tiling.h"
#include "host/gpu/vertex_fetch.h"
#include "console/memory.h"
#include <vk_mem_alloc.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace host {
namespace vk_detail {

using namespace gpu_detail;

inline uint32_t RegGet(const console::RegFile& regs, uint32_t off) { return regs.get(off); }

inline double Seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// SQ_TEX_RESOURCE_WORD4.FORMAT_COMP / FORCE_DEGAMMA: signed, or an sRGB decode of RGB before filtering (alpha
// stays linear; every mip).
inline VkFormat TextureFormat8(uint32_t w4, uint32_t dataFmt) {
    if (TexSigned(w4, dataFmt)) return VK_FORMAT_R8G8B8A8_SNORM;
    return (w4 & (1u << 11)) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
}

// The host format of a converted texture (see TexHostFor).
inline VkFormat HostTexFormat(TexHost host, uint32_t w4, uint32_t dataFmt) {
    switch (host) {
    case TexHost::Rgba16Unorm: return VK_FORMAT_R16G16B16A16_UNORM;
    case TexHost::Rgba16Snorm: return VK_FORMAT_R16G16B16A16_SNORM;
    case TexHost::Rgba16Float: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case TexHost::Rgba32Float: return VK_FORMAT_R32G32B32A32_SFLOAT;
    default: return TextureFormat8(w4, dataFmt);
    }
}

// The host's own block format for BC1-BC5 textures, or VK_FORMAT_UNDEFINED when they are decoded in software.
inline VkFormat NativeBcFormat(uint32_t dataFmt, uint32_t w4, bool haveBc) {
    if (!haveBc) return VK_FORMAT_UNDEFINED;
    const bool srgb = (w4 & (1u << 11)) != 0u;
    switch (dataFmt) {
    case 49: return srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case 50: return srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK;
    case 51: return srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    case 52: return srgb ? VK_FORMAT_UNDEFINED : (TexSigned(w4, 52u) ? VK_FORMAT_BC4_SNORM_BLOCK : VK_FORMAT_BC4_UNORM_BLOCK);
    case 53: return srgb ? VK_FORMAT_UNDEFINED : (TexSigned(w4, 53u) ? VK_FORMAT_BC5_SNORM_BLOCK : VK_FORMAT_BC5_UNORM_BLOCK);
    default: return VK_FORMAT_UNDEFINED;
    }
}

// The guest's component selects (SQ_TEX_RESOURCE_WORD4 DST_SEL_X..W) for a texture the host reads in its own
// block format (the software paths apply them while converting).
inline VkComponentMapping GuestTexSwizzle(uint32_t w4, uint32_t dataFmt) {
    VkComponentMapping m{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    if (w4 == 0u) return m;
    const uint32_t s[4] = {(w4 >> 16) & 7u, (w4 >> 19) & 7u, (w4 >> 22) & 7u, (w4 >> 25) & 7u};
    if (s[0] == 0u && s[1] == 1u && s[2] == 2u && s[3] == 3u) return m;
    auto map = [&](uint32_t sel, VkComponentSwizzle fallback) -> VkComponentSwizzle {
        if (dataFmt == 52u) {
            if (sel == 0u) return VK_COMPONENT_SWIZZLE_R;
            if (sel == 1u || sel == 2u || sel == 4u) return VK_COMPONENT_SWIZZLE_ZERO;
            if (sel == 3u || sel == 5u) return VK_COMPONENT_SWIZZLE_ONE;
            return fallback;
        }
        if (dataFmt == 53u) {
            if (sel == 0u) return VK_COMPONENT_SWIZZLE_R;
            if (sel == 1u) return VK_COMPONENT_SWIZZLE_G;
            if (sel == 2u || sel == 4u) return VK_COMPONENT_SWIZZLE_ZERO;
            if (sel == 3u || sel == 5u) return VK_COMPONENT_SWIZZLE_ONE;
            return fallback;
        }
        switch (sel) {
        case 0: return VK_COMPONENT_SWIZZLE_R;
        case 1: return VK_COMPONENT_SWIZZLE_G;
        case 2: return VK_COMPONENT_SWIZZLE_B;
        case 3: return VK_COMPONENT_SWIZZLE_A;
        case 4: return VK_COMPONENT_SWIZZLE_ZERO;
        case 5: return VK_COMPONENT_SWIZZLE_ONE;
        default: return fallback;
        }
    };
    return {map(s[0], VK_COMPONENT_SWIZZLE_R), map(s[1], VK_COMPONENT_SWIZZLE_G), map(s[2], VK_COMPONENT_SWIZZLE_B), map(s[3], VK_COMPONENT_SWIZZLE_A)};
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
// SIGUSR2 at any time (not on Windows): dump every render target and the next gpu.dump (default 500) draws.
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

// Render-target format kinds (CbFormatToKind): 0 RGBA8, 1 RGBA16F, 2 RGBA32UI, 3 RGBA16UI, 4 RG16 unorm.
static inline VkFormat RtFormat(uint32_t fmtKind) {
    if (fmtKind == 4u) return VK_FORMAT_R16G16_UNORM;
    return fmtKind == 2u ? VK_FORMAT_R32G32B32A32_UINT : fmtKind == 3u ? VK_FORMAT_R16G16B16A16_UINT
         : fmtKind == 1u ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
}

class Impl;

// A host image with memory of its own and its views. Kept alive by ImageRef; destroyed once the GPU is done with it.
struct Image {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;       // the default view: all levels and layers (colour, or depth + stencil)
    VkImageView srgbView = VK_NULL_HANDLE;   // RGBA8 only: the same bytes read and written as sRGB
    VkImageView depthView = VK_NULL_HANDLE;  // depth with stencil: the depth plane alone, for sampling
    VkImageView layerView = VK_NULL_HANDLE;  // a 2D view of layer 0 (2D arrays and cubes: render or copy into one face)
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t width = 0, height = 0, layers = 1, levels = 1;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageViewType viewType = VK_IMAGE_VIEW_TYPE_2D;
    VkImageView Sampled(bool srgb = false) const { return depthView ? depthView : (srgb && srgbView) ? srgbView : view; }
};
using ImageRef = std::shared_ptr<Image>;

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    uint8_t* mapped = nullptr;              // host-visible buffers are mapped for their whole life
    VkDeviceSize size = 0;
};
using BufferRef = std::shared_ptr<Buffer>;

struct CachedTexture {
    ImageRef tex;
    bool srgb = false;  // bound through the image's sRGB view (a render target read with FORCE_DEGAMMA)
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t contentHash = 0;
    uint64_t lastHashDraw = 0; // draw index of the last content check
    uint64_t lastHashFrame = ~0ull; // and the frame it was made in
    uint32_t unchangedStreak = 0;   // consecutive periodic hash checks that saw no change (reset on SURFACE_SYNC)
    // Cubemaps: `tex` is the six faces side by side; `cube` is the real cube texture (with mips) built from it.
    ImageRef cube;
    // Sampling a render target that is larger than the image in it: uv scale and upper clamp.
    float su = 1.0f, sv = 1.0f, mu = 1e30f, mv = 1e30f;
    uint64_t version = 0;            // bumped when `tex` is rewritten in place
    uint64_t cubeVersion = ~0ull;    // `version` the cube was built from
    bool isArray = false;            // `tex` is a 2D array texture (bound to the shader's array slots)
    // Row-ordered textures that are rewritten piecemeal (a glyph page): the guest bytes `tex` was made
    // from, so that a change is found exactly and only the rows that differ are converted again.
    std::vector<uint8_t> shadow;
    VkImageView View() const { return tex ? tex->Sampled(srgb) : VK_NULL_HANDLE; }
};

struct RenderTarget {
    ImageRef color;
    ImageRef depth;
    ImageRef selfCopy; // snapshot handed out when a draw samples the target it renders to
    uint32_t cb0Base = 0;
    uint32_t pitch   = 0;
    uint32_t width   = 0;
    uint32_t height  = 0;
    uint32_t fmtKind = 0;    // see RtFormat
    uint32_t slice = 0;      // slice of a 3D / array surface this target renders
    bool     sliced = false; // part of a thick-tiled 3D surface: never mirrored to guest RAM
    uint32_t guestFmt = 26;  // CB_COLOR_INFO format last rendered with (guest bytes per pixel on readback)
    bool     resident = false;
    bool     dirtyGpu = false;
    ImageRef mipChain;
    bool     mipChainSrgb = false;
    uint64_t mipWrites[16]{};
    CachedTexture asTex{};    // this target's color texture, for direct sampling
    uint64_t depthSeq = 0; // bumped on every depth write / clear
    uint64_t writeSeq = 0; // last GPU write order (newest alias of an address wins)
    // Multisampling: the samples, the host's own, kept beside the plain image. A multisampled pass draws into
    // them and averages them into `color` when it ends. They hold the target's contents while msSeq == writeSeq;
    // after any other write they are filled again from `color`.
    ImageRef msColor;
    uint64_t msSeq = ~0ull;
};

// A guest depth buffer, identified by its address (DB_DEPTH_BASE). It is its own surface: the guest
// binds it with whichever colour target it likes, and can keep it across several colour targets.
struct DepthBuffer {
    ImageRef tex;
    uint32_t width = 0, height = 0;
    uint64_t seq = 0;          // bumped on every depth write / clear
    bool stencil = false;      // `tex` has a stencil plane, else it is D32_SFLOAT
    CachedTexture asTex{};     // sampled copy (created on demand)
    uint64_t asTexSeq = ~0ull;
};

// The samples of a depth surface (a render target's own or a guest depth buffer), by its plain image. Valid while
// `plain` is still that image and `seq` is its owner's depth sequence. A pass keeps sample 0 in the plain image.
struct MsDepth {
    std::weak_ptr<Image> plain;
    ImageRef tex;
    uint64_t seq = ~0ull;
};

struct AliasTexture { CachedTexture tex{}; uint64_t srcSeq = ~0ull; };

// Largest surface the chip addresses (13-bit width and height fields).
static constexpr uint32_t kMaxSurface = 8192u;

// The descriptor set every draw binds (see FinalizeResources in shader.cpp): binding numbers.
static constexpr uint32_t kBindPsConsts = 0, kBindVsConsts = 1, kBindPsScale = 2, kBindVsScale = 3, kBindRop = 4;
static constexpr uint32_t kBindTex2D = 16, kBindTexCube = 32, kBindTexArr = 48, kBindSampler = 64, kBindVsTex = 80, kBindVsSampler = 96;
// The geometry stage's and stream-out's storage buffers (the compute programs, and the copy program's ring).
static constexpr uint32_t kBindVin = 112, kBindVinst = 113, kBindRingIn = 114, kBindRingOut = 115, kBindIdxOut = 116, kBindRecords = 117,
                          kBindList = 118;
static constexpr uint32_t kBindCount = 119;

} // namespace vk_detail

using namespace vk_detail;

struct Renderer::Impl {
    explicit Impl(Renderer& owner) : o(owner) {}
    ~Impl();
    Renderer& o;

    vk::Context* vk = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    VmaAllocator vma = VK_NULL_HANDLE;
    VkFormat depthStencilFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
    bool haveBc = false;            // the host reads BC1-BC5 itself
    bool float32Filter = false;     // the host filters 32-bit float textures
    bool haveLogicOp = false, haveDualSource = false, haveMirrorClamp = false, haveAniso = false;
    bool haveFullIndex = false;     // 32-bit index values up to 0xFFFFFFFE (the geometry stage's "no vertex" marker)
    VkDeviceSize bufferAlign = 256; // offsets of storage-buffer ranges

    // ---- submissions -----------------------------------------------------------------------------
    VkSemaphore timeline = VK_NULL_HANDLE;
    uint64_t nextSerial = 1;        // the value the batch being recorded will signal
    uint64_t lastSubmitted = 0;     // the value the newest submitted batch signals
    uint64_t Completed();           // the newest value the GPU has signalled
    void WaitFor(uint64_t serial);  // until the GPU has finished batch `serial`
    // One batch's command buffers and descriptor pools; reused once the GPU has finished the batch.
    struct Slot {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE, up = VK_NULL_HANDLE;
        std::vector<VkDescriptorPool> descriptors;
        size_t descriptorsUsed = 0;
        uint64_t serial = 0;
    };
    std::vector<Slot> slots;
    Slot* batch = nullptr;          // the open batch (null: nothing recorded)
    bool upUsed = false;            // its `up` buffer has commands
    VkCommandBuffer Cmd();          // the batch's command buffer, the batch opened on demand
    VkCommandBuffer Up();           // the buffer that runs before it (new images made ready)
    VkDescriptorSet NewSet(VkDescriptorSetLayout layout);
    // A global memory barrier: everything recorded before (any stage, any access) before everything after.
    void Barrier(VkCommandBuffer cmd);

    // ---- objects and their lifetime ------------------------------------------------------------
    struct Grave { uint64_t serial; Image* image; Buffer* buffer; };
    std::deque<Grave> graveyard;
    std::mutex graveLock;
    void Retire(Image* i);
    void Retire(Buffer* b);
    void Collect(bool all = false);
    // usage: VK_IMAGE_USAGE_*; viewType: of the default view. The image is GENERAL and its contents undefined.
    // Multisampling (see RenderTarget::msColor). HostSamples: the most the device draws of those asked for.
    VkSampleCountFlags sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    std::unordered_map<Image*, MsDepth> msDepths;
    std::unordered_map<uint32_t, VkPipeline> msFillPipes; // (samples << 8) | colour kind, or 0x80 / 0x81 for depth
    VkShaderModule msFillVs = VK_NULL_HANDLE, msFillColour = VK_NULL_HANDLE, msFillDepth = VK_NULL_HANDLE;
    uint32_t encSamples = 1;
    Image* encMsDepth = nullptr;
    // The guest's sample positions (PA_SC_AA_SAMPLE_LOCS, see SampleLocations in vk_draw.cpp): set dynamically,
    // and a pass holds one set (VkPhysicalDeviceSampleLocationsPropertiesEXT::variableSampleLocations is not asked for).
    bool haveSampleLocs = false;
    PFN_vkCmdSetSampleLocationsEXT cmdSetSampleLocations = nullptr;
    uint64_t encLocs = 0;
    uint32_t HostSamples(uint32_t wanted) const {
        while (wanted > 1u && !(sampleCounts & wanted)) wanted >>= 1;
        return wanted;
    }
    VkPipeline MsFillPipeline(uint32_t samples, uint32_t kind);
    bool FillSamples(const ImageRef& src, const ImageRef& ms, uint32_t kind);
    Image* PrepareSamples(RenderTarget& rt, const ImageRef& depth, uint64_t depthSeq, uint32_t samples);

    ImageRef MakeImage(VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, uint32_t layers = 1, uint32_t levels = 1,
                       VkImageViewType viewType = VK_IMAGE_VIEW_TYPE_2D, const VkComponentMapping* swizzle = nullptr,
                       uint32_t samples = 1);
    BufferRef MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible, bool readback = false);
    // Puts `bytes` into the image (level, layer) before the batch (a new image nothing has used yet).
    void UploadNew(const ImageRef& img, const void* bytes, uint32_t w, uint32_t h, uint32_t rowBytes, uint32_t level = 0,
                   uint32_t layer = 0, uint32_t x = 0, uint32_t y = 0);
    // The same, in command order (the batch's own buffer): work recorded before still sees the old contents.
    void UploadOrdered(const ImageRef& img, const void* bytes, uint32_t w, uint32_t h, uint32_t rowBytes, uint32_t level = 0,
                       uint32_t layer = 0, uint32_t x = 0, uint32_t y = 0);
    void Upload(VkCommandBuffer cmd, const ImageRef& img, const void* bytes, uint32_t w, uint32_t h, uint32_t rowBytes, uint32_t level,
                uint32_t layer, uint32_t x, uint32_t y);
    // Bytes in host memory for a copy: a slice of the ring set's staging buffer, or a buffer of its own.
    BufferRef Stage(size_t bytes, VkDeviceSize& offset);
    // Image contents to host memory: records the copy, runs everything recorded and waits. Rows of w * texelBytes.
    bool ReadImage(const ImageRef& img, uint32_t w, uint32_t h, uint32_t texelBytes, std::vector<uint8_t>& out,
                   VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT);

    VkSampler linearSampler = VK_NULL_HANDLE;
    VkSampler nearestSampler = VK_NULL_HANDLE;
    VkSampler atlasSampler = VK_NULL_HANDLE; // unit 15: cube maps (trilinear) and slice atlases
    std::unordered_map<uint64_t, VkSampler> samplerCache;
    // Guest sampler state (SQ_TEX_SAMPLER_WORD0 / 1) -> host sampler.
    VkSampler GuestSampler(const console::RegFile& regs, uint32_t base);

    // Per-batch ring buffers: every draw of a batch gets its own slice, so draws can be recorded
    // back to back into one command buffer and committed together.
    static constexpr size_t kUboSlice = (256u + 16u * 1024u) * 16u + 512u; // worst-case bytes per stage per draw
    static constexpr size_t kUboRing  = 48u * 1024u * 1024u;
    static constexpr size_t kVboRing  = 64u * 1024u * 1024u;
    static constexpr size_t kIboRing  = 16u * 1024u * 1024u;
    static constexpr size_t kStageRing = 64u * 1024u * 1024u;
    static constexpr uint32_t kMaxBatchDraws = 2048u;
    // Converted vertex blocks of meshes whose guest bytes were the same on two draws running: the block is
    // kept in its own buffer and reused while the guest bytes still check out (every byte is checked on
    // every draw). Purely a host-side saving: what is drawn is the same converted data either way.
    struct MeshEntry {
        uint64_t hash = 0;
        BufferRef buf;
        size_t bytes = 0;
        std::list<uint64_t>::iterator position;
    };
    std::list<uint64_t> meshOrder;
    static constexpr size_t kMeshEntries = 65536;
    void EvictOldestMesh();
    std::unordered_map<uint64_t, MeshEntry> meshCache;
    size_t meshBytes = 0;
    static constexpr size_t kMeshCacheBytes = 768u * 1024u * 1024u;
    static constexpr size_t kMaxTexBytes = 32u * 1024u * 1024u;
    BufferRef uboVs, uboPs, vbo, ibo, stage; // the staging set in use
    // Several staging sets: when one fills, its batch is submitted without waiting and the next set is
    // taken. A set is reused only after the batch that last read from it has finished.
    struct RingSet { BufferRef uboVs, uboPs, vbo, ibo, stage; uint64_t last = 0; };
    static constexpr uint32_t kRingSets = 3;
    RingSet ringSets[kRingSets];
    uint32_t ringCur = 0;
    bool AllocRingSet(RingSet& r);
    // Staging set full: submit what is recorded and carry on in the next set without waiting for the GPU.
    void FlushStaging();
    size_t uboOff = 0, vboOff = 0, iboOff = 0, stageOff = 0;
    uint32_t batchDraws = 0;

    CachedTexture dummyTex{};
    ImageRef dummyCube, dummyArr;
    std::unordered_map<uint64_t, AliasTexture> arrayCache; // 2D array textures, by address / size / source kind
    // Keep the physical base separate so a color write drops all views in one lookup.
    using TextureView = std::array<uint32_t, 10>;
    std::map<uint32_t, std::map<TextureView, CachedTexture>> uploads;
    struct FastTexSlot { uint32_t physAddr = 0; TextureView key{}; CachedTexture* ptr = nullptr; uint64_t epoch = 0; };
    static constexpr uint32_t kFastTexSlots = 256u;
    std::array<FastTexSlot, kFastTexSlots> fastTex{};
    uint64_t texFastEpoch = 1;
    std::unordered_map<uint64_t, RenderTarget>  rtCache;
    std::unordered_map<uint32_t, RenderTarget*> latestRtByBase; // O(1) lookup of newest RT per guest base address
    void TouchRt(RenderTarget& rt) { rt.writeSeq = ++writeSeq; latestRtByBase[rt.cb0Base] = &rt; }
    std::unordered_map<uint64_t, AliasTexture>  aliasCache;
    std::unordered_map<uint32_t, DepthBuffer>   depthBufs;   // DB_DEPTH_BASE -> depth buffer
    std::unordered_map<uint32_t, RenderTarget> depthOnlyRts; // (width << 16 | height) -> colour stand-in for depth-only draws
    BufferRef depthStage;  // see CopyDepthPlane
    uint64_t writeSeq = 0;

    // ---- the open render pass (kept across consecutive draws to one target) --------------------
    bool passOpen = false;
    RenderTarget* encRt = nullptr;
    bool encSrgb = false;
    Image* encDepth = nullptr;   // depth image attached to the open pass
    VkPipeline encPipe = VK_NULL_HANDLE;
    bool encStateValid = false;  // the cached dynamic state below holds for the open pass
    uint32_t encDepthCtl = ~0u, encRefFront = ~0u, encRefBack = ~0u;
    bool encStencilOn = false;
    VkCullModeFlags encCull = VK_CULL_MODE_NONE;
    VkFrontFace encFront = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    float encBias = 0.0f, encSlope = 0.0f;
    VkViewport encVp{};
    VkRect2D encScissor{};
    bool encBlendColorSet = false;
    float encBlendRgba[4] = {};
    // samples > 1: drawn into rt.msColor and msDepth (the samples of `depth`), averaged into the plain images at the end.
    void BeginPass(RenderTarget& rt, bool srgb, Image* depth, uint32_t samples = 1, Image* msDepth = nullptr);
    void EndEncoder();

    // ---- scan-out ------------------------------------------------------------------------------
    // Copies of scan-out targets the window draws from (see vk::ScanImage): a few per address, used in turn, so
    // that a copy is never overwritten while the window may still be drawing it.
    struct ScanSet { ImageRef images[4]; vk::ScanImage scan[4]; uint32_t next = 0; };
    std::unordered_map<uint64_t, ScanSet> scanSets;
    vk::ScanImage* ScanoutTexture(uint32_t cb0Base);

    // ---- statistics ----------------------------------------------------------------------------
    double stWaitSecs = 0; uint64_t stWaits = 0;
    uint64_t stPasses = 0, stCopies = 0, stSelfCopies = 0, stMips = 0, stDraws = 0, stDepthCopies = 0, stSliceCopies = 0, stAliasCopies = 0;
    void Flush(int reason);
    // Submits what is recorded without waiting. False when nothing was recorded.
    bool Submit();

    void CopyImage(const ImageRef& src, uint32_t w, uint32_t h, const ImageRef& dst, uint32_t dstX = 0, uint32_t dstLayer = 0,
                   uint32_t dstLevel = 0, uint32_t srcX = 0);
    // Copies the depth plane of a depth buffer into a layer of a D32_SFLOAT image.
    void CopyDepthPlane(const ImageRef& src, uint32_t w, uint32_t h, const ImageRef& dst, uint32_t layer);
    // Fills levels 1.. of `img` from level 0, each from the one above (box filter).
    void GenerateMips(const ImageRef& img);

    // 2D array texture (SQ_TEX_RESOURCE dim 5). Its layers are slices of one surface: depth-buffer slices
    // (shadow cascades), colour-target slices drawn one at a time, or plain texture data in guest memory.
    CachedTexture* GetOrCreateArrayTexture(console::Bus& bus, uint32_t layers, uint32_t w2, uint32_t w3, uint32_t w4, uint32_t w5, uint32_t texW, uint32_t texH,
                                           uint32_t pitch, uint32_t tileMode, uint32_t dataFmt, uint32_t physAddr, uint32_t bankSwizzle,
                                           const std::unordered_set<uint32_t>* linearCbBases);
    // Build (or refresh) the cube texture of a six-face atlas, with a full mip chain: the guest picks blurrier
    // levels for rough surfaces, so sampling level 0 only makes everything mirror-shiny.
    // The mips are box-filtered from level 0 here rather than read from the guest's own mip chain.
    ImageRef EnsureCube(CachedTexture* ct);

    // Draw `src` (its top-left srcW x srcH region) over the whole of `dst`.
    // With dstW and dstH: over the top-left dstW x dstH of `dst` only, the rest of it kept.
    void ScaledCopy(const ImageRef& src, uint32_t srcW, uint32_t srcH, const ImageRef& dst, uint32_t dstKind, bool nearest,
                    uint32_t dstW = 0, uint32_t dstH = 0);
    VkDescriptorSetLayout blitSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout blitLayout = VK_NULL_HANDLE;
    VkPipeline blitPipe[5] = {}; // by destination format kind

    // Clears the depth plane (clearDepth), the stencil plane (stencil >= 0) or both; the other is kept.
    void ClearDepthTex(const ImageRef& tex, float depth, int stencil = -1, bool clearDepth = true);
    void ClearDepth(RenderTarget& rt, float depth);
    // The depth buffer at a guest address, at least w x h (it grows, keeping its contents, when a larger
    // colour target is bound with it), with a stencil plane when the guest's format has one.
    DepthBuffer* GetDepthBuffer(uint32_t dbBase, uint32_t w, uint32_t h, bool stencil);

    // Read a render target's color image back (host texel layout). Runs everything recorded first.
    void ReadColor(const RenderTarget& rt, std::vector<uint8_t>& out);

    // ---- setup -------------------------------------------------------------------------------
    bool Init();

    // ---- render targets ----------------------------------------------------------------------
    RenderTarget* LatestRt(uint32_t base);
    RenderTarget* GetOrCreateRenderTarget(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch,
                                          uint32_t cb0Format = 26u, uint32_t slice = 0);
    // A draw with colour writes off renders into the depth surface alone, and that surface can be larger
    // than (or unrelated to) whatever colour target is still bound: a shadow map drawn while the screen
    // target is bound. Such draws get a scratch colour attachment of the depth surface's size that is never
    // written (write mask 0) and never read.
    RenderTarget* DepthOnlyTarget(uint32_t width, uint32_t height);

    // Compression results still only on the GPU (see ExecuteDraw), oldest first.
    struct IntWrite {
        ImageRef color;
        uint32_t fmtKind = 0, width = 0, height = 0, pitch = 0, tileMode = 0, base = 0, swizzle = 0, span = 0;
    };
    std::vector<IntWrite> intWrites;
    // The queued results are complete once the batch holding their draws has run. It is submitted as soon as a
    // draw to another kind of target follows, so the host GPU starts on it while the rest of the frame is still
    // being recorded, and the copy later waits for that batch only.
    bool intKick = false;                 // draws to compression targets recorded but not yet submitted
    void KickIntWrites();
    uint32_t intLo = 0xFFFFFFFFu;
    uint64_t intHi = 0;
    // Copies every queued compression result into guest memory. Called before anything can read it:
    // a draw that samples that memory, a CPU-visible completion (event, idle ring), a surface readback.
    void ResolveIntWrites(console::Bus& bus);

    void FlushRenderTarget(console::Bus& bus, uint32_t cb0Base);
    // Double-buffered readback for the 60 Hz scan-out of the GamePad stream (ReadRenderTargetRgba8).
    struct AsyncReadback { BufferRef buf; uint64_t serial = 0; uint32_t w = 0, h = 0; bool valid = false; };
    AsyncReadback readback[2];
    uint32_t readbackCur = 0;
    bool ReadRenderTargetRgba8(uint32_t cb0Base, uint32_t w, uint32_t h, std::vector<uint8_t>& out, bool allowAsync = false);

    static void WritePpm(const char* path, const RenderTarget& rt, const std::vector<uint8_t>& px);
    // Debug: write every resident render target to <debug folder>/rtdump/d<draw>_<base>_<w>x<h>_w<seq>.ppm (RGB, alpha dropped).
    void DumpAllRenderTargets(uint64_t tag);

    bool GpuClear(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, bool srgb, const float rgba[4]);
    bool GpuClearDepth(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, float depth, uint32_t dbBase,
                       bool dbStencil, int stencil, bool clearDepth);
    bool GpuBlit(uint32_t dstBase, uint32_t dstW, uint32_t dstH, uint32_t dstPitch, uint32_t dstFormat, uint32_t srcBase, uint32_t srcW, uint32_t srcH,
                 bool resolve, uint32_t rectW, uint32_t rectH);

    // Guest memory behind an uploaded texture is compared (by hash) with what was uploaded, but not at
    // every draw: again after 256 draws, and within one frame only after 2048.
    uint64_t frameEpoch = 0;
    bool HashStillFresh(const CachedTexture& t) const;
    // A depth buffer bound as a texture (depth of field, soft particles): hand out a sampled copy,
    // refreshed when the depth has changed.
    CachedTexture* DepthAsTexture(uint32_t dbBase, uint32_t texW, uint32_t texH);

    // ---- textures ----------------------------------------------------------------------------
    // A tiled RGBA8 resource can have its mip levels rendered as separate color targets.
    // Snapshot their logical regions in command order, excluding power-of-two tile padding.
    ImageRef ColorMipChain(RenderTarget& rt, uint32_t tile, uint32_t w3, uint32_t last, bool srgb);
    CachedTexture* GetOrCreateTexture(console::Bus& bus, uint32_t texSlot, const console::RegFile& regs,
                                      const std::unordered_set<uint32_t>* linearCbBases);

    // ---- pipelines ---------------------------------------------------------------------------
    // Host-only work between two points where no renderer state is in flux (see Renderer::slowWork_).
    struct SlowWork {
        Impl& i; const bool on;
        explicit SlowWork(Impl& x, bool allow = true) : i(x), on(allow && x.o.slowWork_ && x.intWrites.empty()) { if (on) i.o.slowWork_(true); }
        ~SlowWork() { if (on) i.o.slowWork_(false); }
    };
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    std::string pipelineCachePath;
    void LoadPipelineCache();
    void SavePipelineCache();
    // Shader modules and their sources live for the renderer's lifetime. Different guest programs can translate to
    // the same source.
    std::unordered_map<std::string_view, VkShaderModule> sourceModules;
    std::unordered_map<const CompiledShader*, VkShaderModule> modules;  // VK_NULL_HANDLE = failed to compile
    VkShaderModule Module(const CompiledShader& cs);
    std::unordered_map<uint64_t, VkPipeline> pipeCache;   // VK_NULL_HANDLE = failed to build
    // blendOn / blendCtrl: the target's bit of CB_COLOR_CONTROL.TARGET_BLEND_ENABLE and its blend control
    // word. rop: 0, or 0x100 | the ROP3 code of a logic operation. stencilFormat: the pass's depth attachment
    // has a stencil plane. topology: the host primitive. noYield: do not hand the registers to the guest while
    // building (the draw is already being recorded).
    VkPipeline GetOrCreatePipeline(const CompiledShader& vs, const CompiledShader& ps, bool blendOn, uint32_t blendCtrl, uint32_t fmtKind,
                                   bool srgb, uint32_t targetMask, bool stencilFormat, VkPrimitiveTopology topology, uint32_t rop,
                                   bool noYield = false, uint32_t samples = 1, bool alphaToMask = false);

    // The compute programs of the geometry stage and of stream-out (CompiledShader::stage Compute), by program.
    std::unordered_map<const CompiledShader*, VkPipeline> computePipes; // VK_NULL_HANDLE = failed to build
    VkPipeline GetOrCreateComputePipeline(const CompiledShader& cs);
    // The geometry stage's rings and index list (the host's own, see shader.h), and stream-out's records.
    BufferRef geoRing1, geoRing2, geoList, soRecords;
    std::vector<uint32_t> soList;
    RenderTarget soNoRt; // what a stream-out draw has in place of a colour target

    bool ExecuteDraw(console::Bus& bus, const R700DrawState& s);
};

} // namespace host
