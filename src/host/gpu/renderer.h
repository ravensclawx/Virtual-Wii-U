#pragma once
#include <string>
#include "console/latte/gpu/reg_file.h"
#include "host/gpu/shader.h"
#include <cstdint>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <vector>

namespace console {
class Bus;
}

namespace host {

// What a stream-out draw produced: one record of 32 dwords per vertex (raw bits), of which the shader
// wrote the dwords in `dwordMask`.
struct StreamOutResult {
    // Borrow the completed shared Metal buffer until the next stream-out draw.
    std::span<const uint32_t> dwords;
    uint32_t count = 0;
    uint32_t dwordMask = 0;
    uint32_t perPrim = 1;      // from a geometry program: vertices of each primitive (only whole ones are written)
    uint32_t nextPrim = 0;     // not 0: a geometry draw done in parts goes on from this primitive
    uint32_t buffer = 0;       // in: which stream-out buffer's writes (MEM_STREAM0..3) to capture
};

struct R700DrawState {
    uint32_t itOp = 0;         // 0x27=DRAW_INDEX_2, 0x2D=DRAW_INDEX_AUTO, 0x2E=DRAW_INDEX_IMMD
    uint32_t vtxCount = 0;
    uint32_t numInstances = 1;   // IT_NUM_INSTANCES
    uint32_t primType = 4;     // R700 VGT_PRIMITIVE_TYPE (4=TRILIST, 5=TRIFAN, 6=TRISTRIP, 19=QUADLIST)
    uint32_t indexType = 0;    // 0=16-bit, 1=32-bit
    uint32_t indexSwap = 1;    // VGT_DMA_INDEX_TYPE SWAP_MODE (0 = indices are low byte first in memory)
    uint32_t baseVertex = 0;   // SQ_VTX_BASE_VTX_LOC: added to every vertex index before the fetch
    uint32_t startInstance = 0; // SQ_VTX_START_INST_LOC: added to the instance index of per-instance fetches
    uint32_t indexAddr = 0;    // Physical address for DRAW_INDEX_2
    const uint32_t* immdIndices = nullptr;

    // Color target 0
    uint32_t cb0Base = 0;
    uint32_t cb0Pitch = 0;
    uint32_t cb0Width = 0;
    uint32_t cb0Height = 0;
    uint32_t cb0Format = 0;
    uint32_t cb0TileMode = 0;
    uint32_t cb0Slice = 0;       // CB_COLOR_VIEW first slice (3D / array targets)
    uint32_t psColorExport = 0;  // which pixel shader color export feeds this target (multiple render targets)
    uint32_t cbColorCtrl = 0;
    uint32_t cbBlend0Ctrl = 0;
    uint32_t dbDepthCtrl = 0;

    // Viewport
    float vpScaleX = 640.0f, vpOffsetX = 640.0f;
    float vpScaleY = -360.0f, vpOffsetY = 360.0f;
    float vpScaleZ = 0.5f, vpOffsetZ = 0.5f;

    // Shader physical addresses
    uint32_t fsAddr = 0;
    uint32_t vsAddr = 0;
    uint32_t psAddr = 0;
    // With a geometry stage: the title's vertex program and the geometry program (vsAddr is then the copy program).
    uint32_t esAddr = 0;
    uint32_t gsAddr = 0;
    uint32_t geoFirstPrim = 0; // the part of a geometry draw that begins at this primitive
    uint32_t psInputCntl[16]{};
    uint32_t numPsInputs = 0;

    // Register snapshot pointers (owned by LatteGpu during call)
    const console::RegFile* regs = nullptr;
    const uint32_t* aluConsts = nullptr; // 1024 PS words then 1024 VS words (registers 0x30000..0x31FFF)
    const std::unordered_set<uint32_t>* linearCbBases = nullptr;
    // Set for a stream-out draw: run only the vertex shader and return what it writes with MEM_STREAM.
    StreamOutResult* streamOut = nullptr;
};

// Metal 3D renderer for Latte R700 draw calls (works without a window).
// Translates R700 shaders via R700ShaderCompiler, untiles R700 textures, renders into
// GPU-resident render targets and writes them back to guest color-buffer RAM on demand.
class Renderer {
public:
    Renderer();
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    bool Init();

    // Execute a single R700 draw call. Returns true if rendered.
    bool ExecuteDraw(console::Bus& bus, const R700DrawState& state);
    // Color buffer bases written by the last ExecuteDraw through additional render targets (CB1..CB7).
    const std::vector<uint32_t>& ExtraTargetsWritten() const { return extraTargets_; }
    void SyncTextureCache(uint32_t base, uint64_t bytes);
    void NotifyColorBufferWritten(uint32_t cb0Base, uint32_t ramPitch = 0, uint32_t ramHeight = 0);
    void FlushRenderTarget(console::Bus& bus, uint32_t cb0Base);
    // Direct RGBA8 readback of a GPU-resident render target into `out` (w*h*4 bytes) without writing back to guest RAM.
    bool ReadRenderTargetRgba8(uint32_t cb0Base, uint32_t w, uint32_t h, std::vector<uint8_t>& out, bool allowAsync = false);
    // Puts GPU results that are still queued (texture compression output) into guest memory. Must run
    // before the guest CPU can learn that the commands producing them have finished.
    void ResolveDeferredWrites(console::Bus& bus);
    void InvalidateRenderTarget(uint32_t cb0Base);
    // GPU-side replacements for the CPU clear / scan-buffer copy path (keep render targets resident).
    bool GpuClear(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, bool srgb, const float rgba[4]);
    // dbStencil: the depth buffer's format has a stencil plane (DB_DEPTH_INFO). stencil >= 0: fill the
    // stencil plane with that value. clearDepth false: leave the depth plane as it is.
    bool GpuClearDepth(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, float depth, uint32_t dbBase = 0,
                       bool dbStencil = false, int stencil = -1, bool clearDepth = true);
    // resolve: the chip's resolve copy (pixel for pixel, the part both surfaces have); else `src` is
    // scaled to the drawn rectangle (zero means the whole attachment).
    bool GpuBlit(uint32_t dstBase, uint32_t dstW, uint32_t dstH, uint32_t dstPitch, uint32_t dstFormat,
                 uint32_t srcBase, uint32_t srcW, uint32_t srcH, bool resolve = false, uint32_t rectW = 0, uint32_t rectH = 0);
    // Commit all recorded work and wait for it (also done automatically when needed).
    // reason: 0 external/present, 2 readback, 5 RT upload, 6 ring full, 7 debug dump
    void FlushBatch(int reason = 0);
    void SubmitFrame(); // submit the recorded draws without waiting for the GPU
    // Scan-out without a read-back: submits pending draws and returns the renderer's texture of the
    // render target at `cb0Base` (nullptr when the newest image is in guest RAM instead).
    void* ScanoutTexture(uint32_t cb0Base);
    uint64_t flushReasons_[8] = {};
    // Called with true before and false after host-only work that can take long (building a shader or
    // a pipeline the host has not cached): the owner may let the guest CPUs at the registers meanwhile.
    // Not called while results are still owed to guest memory (see ResolveDeferredWrites).
    std::function<void(bool)> slowWork_;
    uint64_t drawsExecuted() const { return drawsExecuted_; }
    uint64_t texReuploads_ = 0;
    uint64_t texUploads_ = 0;      // textures converted from guest memory
    uint64_t texUploadBytes_ = 0;
    uint64_t texHashBytes_ = 0;    // guest texture bytes hashed to detect changes
    double gpuWaitSecs_ = 0;       // time spent waiting for the host GPU to finish submitted work


private:
    struct Impl;
    [[maybe_unused]] Impl* impl_ = nullptr;
    [[maybe_unused]] bool ready_ = false;
    bool initFailed_ = false;
    // CPU fallback blits can precede Metal initialization.
    struct RamSurface { uint32_t pitch, height; };
    std::unordered_map<uint32_t, RamSurface> ramSurfaces_;
    std::vector<uint32_t> extraTargets_;
    R700ShaderCompiler shaderCompiler_;
    uint64_t drawsExecuted_ = 0;
};

// The folder the renderer's debug files are written to and read from (renderer.mm says which). Call before the
// renderer is used; without it: the folder in dump.dir, else Virtual-Wii-U in the system's temporary folder.
void SetDebugDir(const std::string& dir);

} // namespace host
