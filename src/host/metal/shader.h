#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>

namespace console {
class Bus;
}

namespace host {

enum class ShaderStage {
    Vertex,
    Pixel,
};

struct VertexAttribDesc {
    uint32_t bufferId = 0;   // SQ_VTX_CONSTANT index relative to VS base (160)
    uint32_t offset   = 0;   // Byte offset within vertex stride
    uint32_t dstGpr   = 0;   // Target R[dstGpr] in VS
    uint32_t dataFmt  = 0;   // R700 FMT_*
    uint32_t numFmt   = 0;   // 0=NORM, 1=INT, 2=SCALED
    bool     isSigned = false;
    uint8_t  endianSwap = 0xFF;        // fetch instruction ENDIAN_SWAP: 0 none, 1 bytes in 16 bits, 2 bytes in 32 bits (0xFF: by format)
    uint8_t  dstSel[4] = {0, 1, 2, 3}; // 0=X,1=Y,2=Z,3=W,4=0.0,5=1.0,7=MASK
    bool     perInstance = false;      // fetch instruction FETCH_TYPE 1: indexed by the instance number
};

struct CompiledShader {
    ShaderStage stage = ShaderStage::Vertex;
    std::string source;                    // Metal Shading Language; entry point "vmain" / "pmain"
    std::vector<VertexAttribDesc> attribs; // Populated for Vertex shaders (from FS)
    uint32_t usedTexturesMask = 0;         // Bitmask of TEX resource IDs (0..15)
    uint32_t usedConstMask    = 0;         // Bitmask of used ALU const / uniform blocks
    uint32_t aluVec4Count = 0; // prefix of C[256] accessed by this stage
    // Uniform blocks are packed back to back after C[256]: block b occupies U[ubOff[b] .. +ubCnt[b]) (vec4s).
    uint32_t ubOff[16] = {};
    uint32_t ubCnt[16] = {};
    uint32_t ubTotal   = 0;
    uint32_t colorExportMask = 0;          // Pixel shaders: which color targets (0..7) the shader exports to
    uint32_t soDwordMask = 0;              // Stream-out variant: which dwords of the record the shader writes
    bool     valid = false;
};

// The geometry stage. With VGT_GS_MODE (0x28A40) bits 0-1 = 3 the chip runs three programs where a plain draw
// runs one, and passes vertices between them through two ring buffers in memory:
//   1. SQ_PGM_START_ES (0x28880): the title's vertex program. It has no position or parameter exports; it
//      writes each vertex's outputs with MEM_RING into the first ring (SQ_ESGS_RING_ITEMSIZE, 0x288A8, dwords a vertex).
//   2. SQ_PGM_START_GS (0x2886C): the geometry program, once per input primitive. Registers 0 and 1 hold where
//      the primitive's vertices lie in that ring (R0.x, R0.y, R0.w, R1.x, R1.y, R1.w), R0.z the primitive's
//      number; it reads them with fetches from buffer 0x9F, writes each output vertex with MEM_RING into the second
//      ring (SQ_GS_VERT_ITEMSIZE, 0x288C8, dwords a vertex; SQ_GSVS_RING_ITEMSIZE, 0x288AC, dwords a primitive) and
//      ends it with EMIT_VERTEX (0x15); CUT_VERTEX (0x17) and EMIT_CUT_VERTEX (0x16) end a strip.
//      VGT_GS_OUT_PRIM_TYPE (0x28A6C): 0 points, 1 line strips, 2 triangle strips.
//   3. SQ_PGM_START_VS (0x28858): the "copy" program that comes with the geometry program. Once per emitted vertex
//      it fetches the vertex from the second ring (buffer 0x9F again) and makes the ordinary position and parameter
//      exports, and the MEM_STREAM writes when stream-out is on.
// (From the R600 instruction-set document, the public Linux driver, and two open emulators' reading of the
// driver library, which gives both rings a stride of 4 bytes: the places in R0 and R1 are in dwords.)
// Metal has no geometry stage. Here 1 and 2 run as compute kernels before the draw and 3 is the draw's vertex
// function. The geometry kernel gives each primitive room for the most vertices it can emit and writes an index
// list beside them, strips turned into separate lines and triangles, unused places marked; nothing is read back.
// The rings are the host's own: their contents are NOT written to the guest's ring memory.
enum class GeometryRole : uint32_t {
    None,         // a draw without a geometry stage
    VertexToRing, // 1: kernel over (vertex, instance)
    Geometry,     // 2: kernel over primitives
    Copy,         // 3: vertex function, or with streamOut a kernel over the vertices of the finished primitives
};

// Laid out as GeoParams in the translated programs (buffer 4 of each).
struct GeometryParams {
    uint32_t esItem = 0;     // dwords a vertex in the first ring
    uint32_t vertItem = 0;   // dwords a vertex in the second ring
    uint32_t maxVerts = 0;   // vertices a primitive has room for
    uint32_t perPrim = 0;    // vertices of an input primitive
    uint32_t vertices = 0;   // vertices of one instance in the first ring
    uint32_t prims = 0;      // input primitives of one instance
    uint32_t firstPrim = 0;  // first primitive of this pass, counted through all instances
    uint32_t ringInN = 0;    // dwords in the ring the program reads
    uint32_t perOut = 0;     // vertices of an output primitive
};
static constexpr uint32_t kGeometryNone = 0xFFFFFFFEu; // an index that stands for no vertex

// Decodes AMD R700 (Latte) Fetch, Vertex, and Pixel shaders from guest physical RAM,
// and translates them into Metal Shading Language source (compiled by the renderer).
class R700ShaderCompiler {
public:
    R700ShaderCompiler();
    ~R700ShaderCompiler();

    // Parse Fetch Shader at `fsPhysAddr` (returns vertex attribute descriptors).
    std::vector<VertexAttribDesc> DecodeFetchShader(const console::Bus& bus, uint32_t fsPhysAddr, const uint32_t* vtxSemantic = nullptr);

    // Compile or retrieve cached Vertex Shader (incorporating Fetch Shader attribute map).
    // vtxSemantic: SQ_VTX_SEMANTIC_0..31 (0x28380), entry i = semantic ID loaded into R[i + 1]
    const CompiledShader* GetVertexShader(const console::Bus& bus, uint32_t vsPhysAddr, uint32_t fsPhysAddr, const uint32_t* vtxSemantic = nullptr,
                                          const uint32_t* vsOutId = nullptr, uint32_t screenDims = 0,
                                          uint32_t streamOut = 0,  // streamOut: 1 + n = the variant that captures the MEM_STREAM writes to buffer n
                                          bool flipY = false,      // flipY: the viewport's Y scale is positive (image upside-down)
                                          // cfConst: the registers from SQ_LOOP_CONST_0 (0x3E200) on: 3 x 32 loop constants (pixel,
                                          // vertex, geometry), then SQ_BOOL_CONST_0..2. Null: all zero.
                                          const uint32_t* cfConst = nullptr,
                                          GeometryRole role = GeometryRole::None);

    // Compile or retrieve cached Pixel Shader.
    const CompiledShader* GetPixelShader(const console::Bus& bus, uint32_t psPhysAddr,
                                         const uint32_t* psInputCntl, uint32_t numPsInputs,
                                         const uint16_t* texDepth = nullptr, uint32_t colorExport = 0,
                                         uint32_t alphaTest = 0, // alphaTest: 0 = off, else 8 | compare function
                                         uint32_t intOut = 0,
                                         uint32_t posReg = 0, const uint32_t* cfConst = nullptr,
                                         // outMode: 0x100 | a ROP3 code = combine with the pixel already there (8-bit
                                         // targets); 0x200 = also give export 1 to the blender as the second source
                                         uint32_t outMode = 0); // posReg: 0x100 | register that receives the pixel's window position   // 32 / 16: unsigned-integer colour target of that width


    // Debug probe: the pixel shader at `addr` outputs `expr` (Metal source over the translated registers,
    // e.g. "vec4(R_2.x)") instead of its colour. `cf` >= 0 samples the expression on entry to that control-flow
    // block, -1 at the end of the shader. Set from <debug folder>/psprobe.txt when a frame dump is requested (SIGUSR2).
    void SetPsProbe(uint32_t addr, int cf, std::string expr) { probeAddr_ = addr; probeCf_ = cf; probeExpr_ = std::move(expr); probeVersion_++; }

private:
    std::unordered_map<uint64_t, CompiledShader> vsCache_;
    std::unordered_map<uint64_t, CompiledShader> psCache_;
    // Programs whose translation depends on loop or boolean constants: key without them -> which ones (bit n: loop
    // constant n of the stage, bit 32: the stage's boolean constants).
    std::unordered_map<uint64_t, uint64_t> cfUse_;
    uint32_t probeAddr_ = 0, probeVersion_ = 0;
    int probeCf_ = -1;
    std::string probeExpr_;
};

} // namespace host
