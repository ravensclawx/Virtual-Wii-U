#include <cctype>
#include <charconv>
#include <string_view>
#include "host/gpu/shader.h"
#include "console/memory.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <iomanip>
#include <set>

// A program ends at the instruction marked as its last. This bound only stops a walk through memory that holds
// no program; it was 128 once, and Mii Maker's lit-material pixel shader (155 instructions) lost its end.
static constexpr uint32_t kMaxCf = 2048;

namespace host {

static inline uint32_t ReadShaderWord(const console::Bus& bus, uint32_t physAddr) {
    // R700 shader instructions are little-endian 32-bit dwords in guest RAM
    return __builtin_bswap32(const_cast<console::Bus&>(bus).Read32(physAddr));
}

static inline char ChanChar(uint32_t c) {
    static const char kCh[4] = {'x', 'y', 'z', 'w'};
    return kCh[c & 3u];
}

static inline std::string FloatLit(uint32_t bits) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "uintBitsToFloat(0x%08Xu)", bits);
    return std::string(buf);
}

static uint64_t HashWords(const uint32_t* data, size_t count, uint64_t seed = 14695981039346656037ull) {
    uint64_t h = seed;
    for (size_t i = 0; i < count; i++) {
        h ^= data[i];
        h *= 1099511628211ull;
    }
    return h;
}

R700ShaderCompiler::R700ShaderCompiler() = default;
R700ShaderCompiler::~R700ShaderCompiler() = default;

std::vector<VertexAttribDesc> R700ShaderCompiler::DecodeFetchShader(const console::Bus& bus, uint32_t fsPhysAddr, const uint32_t* vtxSemantic) {
    std::vector<VertexAttribDesc> out;
    if (fsPhysAddr == 0) return out;

    // R700 Fetch Shaders consist of CF instructions (CF_VTX=0x02 / CF_VTX_TC=0x03 + CF_RETURN=0x14)
    // referencing 128-bit VTX_FETCH clauses at fsPhysAddr + cfAddr * 8 (all 32-bit little-endian words).
    for (uint32_t cf = 0; cf < 32; cf++) {
        uint32_t w0 = ReadShaderWord(bus, fsPhysAddr + cf * 8u);
        uint32_t w1 = ReadShaderWord(bus, fsPhysAddr + cf * 8u + 4u);
        if ((w1 >> 29) & 1u) continue; // ALU CF (unlikely in FS)
        uint32_t cfInst = (w1 >> 23) & 0x7Fu;
        bool eop = ((w1 >> 21) & 1u) != 0;
        if (cfInst == 0x02u || cfInst == 0x03u) { // CF_VTX / CF_VTX_TC
            uint32_t vtxAddr  = w0 & 0x3FFFFFu;
            uint32_t vtxCount = (((w1 >> 10) & 0x7u) | (((w1 >> 19) & 1u) << 3)) + 1u; // COUNT + COUNT_3
            for (uint32_t i = 0; i < vtxCount; i++) {
                uint32_t a = fsPhysAddr + (vtxAddr + i * 2u) * 8u;
                uint32_t vw0 = ReadShaderWord(bus, a + 0);
                uint32_t vw1 = ReadShaderWord(bus, a + 4);
                uint32_t vw2 = ReadShaderWord(bus, a + 8);
                VertexAttribDesc d;
                uint32_t vtxInst = vw0 & 0x1Fu;
                uint32_t bufId = (vw0 >> 8) & 0xFFu;
                d.bufferId  = (bufId >= 160u) ? (bufId - 160u) : bufId;
                // VTX_SEMANTIC (inst==1): vw1[7:0] is semantic ID -> maps to R[1 + semanticId] (R0 is VertexID)
                // VTX_FETCH    (inst==0): vw1[6:0] is direct dstGpr (if 0, map to 1 + i)
                uint32_t rawDst = vw1 & 0x7Fu;
                bool semanticUnmapped = false;
                if (vtxInst == 1u) {
                    // VTX_SEMANTIC: vw1[7:0] = semantic ID; the VS input GPR is R[n + 1] where
                    // SQ_VTX_SEMANTIC_n == ID (0xFF = unused slot).
                    uint32_t semId = vw1 & 0xFFu;
                    d.dstGpr = 1u + (semId & 0x1Fu);
                    if (vtxSemantic) {
                        semanticUnmapped = true;
                        for (uint32_t n = 0; n < 32u; n++) {
                            if ((vtxSemantic[n] & 0xFFu) == semId) { d.dstGpr = n + 1u; semanticUnmapped = false; break; }
                        }
                    }
                } else {
                    d.dstGpr = (rawDst == 0u) ? (1u + i) : rawDst;
                }
                d.dstSel[0] = uint8_t((vw1 >> 9)  & 7u);
                d.dstSel[1] = uint8_t((vw1 >> 12) & 7u);
                d.dstSel[2] = uint8_t((vw1 >> 15) & 7u);
                d.dstSel[3] = uint8_t((vw1 >> 18) & 7u);
                // If all dstSel are 0 (uninitialized semantic), default to xyzw
                if (d.dstSel[0] == 0 && d.dstSel[1] == 0 && d.dstSel[2] == 0 && d.dstSel[3] == 0) {
                    d.dstSel[0] = 0; d.dstSel[1] = 1; d.dstSel[2] = 2; d.dstSel[3] = 3;
                }
                d.dataFmt   = (vw1 >> 22) & 0x3Fu;
                d.numFmt    = (vw1 >> 28) & 3u;
                d.isSigned  = ((vw1 >> 30) & 1u) != 0;
                d.offset    = vw2 & 0xFFFFu;
                d.endianSwap = uint8_t((vw2 >> 16) & 3u);
                // FETCH_TYPE (word 0 bits 5-6): 0 = per vertex, 1 = per instance. A step rate other than 1
                // is computed by ALU instructions in the fetch shader itself, which are not run here.
                d.perInstance = ((vw0 >> 5) & 3u) == 1u;
                // Skip trailing dummy zero-padding entries
                if (vw0 == 0 && vw1 == 0 && vw2 == 0) continue;
                if (semanticUnmapped) { for (auto& ds : d.dstSel) ds = 7u; } // VS does not consume it
                out.push_back(d);
            }
        } else if (cfInst == 0x14u || eop) { // CF_RETURN (R700 = 0x14) or EOP
            break;
        }
    }
    return out;
}

namespace {

// One line in the log the first time a kind of instruction is translated, so a run shows which of the
// rarer ones a title really uses.
static void Met(const std::string& what) {
    static std::set<std::string> s_met;
    if (s_met.size() < 200 && s_met.insert(what).second) std::printf("[R700-SHADER] first use: %s\n", what.c_str());
}
// One line the first time something the translator does not model is met.
static void NotModelled(const std::string& what) {
    static std::set<std::string> s_warned;
    if (s_warned.size() < 200 && s_warned.insert(what).second) std::printf("[R700-SHADER] NOT MODELLED: %s\n", what.c_str());
}

// Vec4s reserved for a uniform block that is indexed through the address register (size unknown statically).
static constexpr uint32_t kRelBankVec4s = 1024u;

struct AluClauseCtx {
    uint32_t kcacheBank0 = 0, kcacheBank1 = 0;
    uint32_t kcacheMode0 = 0, kcacheMode1 = 0;
    uint32_t kcacheAddr0 = 0, kcacheAddr1 = 0;
    const char* constPrefix = "vs_c";
    uint32_t* aluVec4Count = nullptr;
    uint32_t* usedConstMask = nullptr;
    uint32_t* bankCount = nullptr; // [16]: vec4s each uniform block needs in the packed U[] array
    bool isPixelShader = false;
};

// Registers are only indexed dynamically by relative addressing; without it each one becomes its own
// variable, declared only if used, so the host compiler keeps them in registers.
static void ScalarizeRegisters(std::string& src) {
    if (src.find("R[clamp(") != std::string::npos) return;
    static const std::string decl = "  vec4 R[128];\n  for (int i = 0; i < 128; i++) R[i] = vec4(0.0);\n";
    const size_t declPos = src.find(decl);
    if (declPos == std::string::npos) return;
    std::string out;
    out.reserve(src.size());
    bool used[128] = {};
    for (size_t i = 0; i < src.size();) {
        if (i >= declPos && i < declPos + decl.size()) { if (i == declPos) out += "@RDECL@"; i = declPos + decl.size(); continue; }
        const bool idStart = (i == 0) || !(std::isalnum(static_cast<unsigned char>(src[i - 1])) || src[i - 1] == '_');
        if (idStart && src[i] == 'R' && i + 2 < src.size() && src[i + 1] == '[' && std::isdigit(static_cast<unsigned char>(src[i + 2]))) {
            size_t j = i + 2;
            unsigned n = 0;
            while (j < src.size() && std::isdigit(static_cast<unsigned char>(src[j]))) n = n * 10u + unsigned(src[j++] - '0');
            if (j < src.size() && src[j] == ']' && n < 128u) {
                used[n] = true;
                out += "R_" + std::to_string(n);
                i = j + 1;
                continue;
            }
        }
        out += src[i++];
    }
    std::string d;
    for (unsigned n = 0; n < 128u; n++) if (used[n]) d += "  vec4 R_" + std::to_string(n) + " = vec4(0.0);\n";
    const size_t at = out.find("@RDECL@");
    out.replace(at, 7, d);
    src.swap(out);
}

// Each guest instruction is one rounded operation on the chip. The host compiler must not merge a multiply and an
// add into one fused operation: two programs that compute the same value with the same instructions in a different
// order (depth pre-pass and shading pass) would then disagree in the last bit. `precise` on the registers forbids
// that for everything that is computed into them (vertex programs; the position depends on nothing else).
static void MakePrecise(std::string& src) {
    auto all = [&](const std::string& from, const std::string& to) {
        for (size_t at = 0; (at = src.find(from, at)) != std::string::npos; at += to.size()) src.replace(at, from.size(), to);
    };
    all("\n  vec4 R_", "\n  precise vec4 R_");
    all("\n  vec4 R[128];", "\n  precise vec4 R[128];");
    all("vec4 PV = vec4(0.0); float PS = 0.0;", "precise vec4 PV = vec4(0.0); precise float PS = 0.0;");
    all("  vec4 vpos;", "  precise vec4 vpos;");
}

static const char* ArIndex(uint32_t indexMode) {
    switch (indexMode) {
    case 0: return "AR.x";
    case 1: return "AR.y";
    case 2: return "AR.z";
    case 3: return "AR.w";
    case 4: return "aL"; // INDEX_LOOP: the loop index
    default: // 5 GLOBAL, 6 GLOBAL_AR_X: the document does not say what they index by
        NotModelled("register index mode " + std::to_string(indexMode) + " (taken as no index)");
        return "0";
    }
}

// Uniform blocks are packed into one U[] array: block b starts at the constant KB<b> and holds KS<b> vec4s
// (both emitted by FinalizeUniformDecl once the whole shader has been scanned).
static std::string KcacheRef(const AluClauseCtx& ctx, uint32_t bank, uint32_t idx, bool rel, uint32_t indexMode) {
    bank &= 15u;
    if (ctx.usedConstMask) *ctx.usedConstMask |= (1u << bank);
    std::string b = std::to_string(bank);
    if (rel) {
        if (ctx.bankCount) ctx.bankCount[bank] = std::max(ctx.bankCount[bank], kRelBankVec4s);
        return std::string(ctx.constPrefix) + ".U[KB" + b + " + clamp(" + std::to_string(idx) + " + " + ArIndex(indexMode) +
               ", 0, KS" + b + " - 1)]";
    }
    if (ctx.bankCount) ctx.bankCount[bank] = std::max(ctx.bankCount[bank], idx + 1u);
    return std::string(ctx.constPrefix) + ".U[KB" + b + " + " + std::to_string(idx) + "]";
}

static std::string DecodeAluSrc(uint32_t sel, uint32_t chan, bool neg, bool absFlag, bool rel, uint32_t indexMode,
                                const uint32_t lit[4], const AluClauseCtx& ctx) {
    std::string s;
    char ch = ChanChar(chan);
    if (rel && indexMode == 4u && (sel < 192u || (sel >= 256u && sel < 512u))) Met("loop-relative register or constant");
    if (sel < 128u) {
        if (rel) s = "R[clamp(" + std::to_string(sel) + " + " + ArIndex(indexMode) + ", 0, 127)]." + ch;
        else     s = "R[" + std::to_string(sel) + "]." + ch;
    } else if (sel >= 128u && sel < 160u) {
        s = KcacheRef(ctx, ctx.kcacheBank0, ctx.kcacheAddr0 * 16u + (sel - 128u), rel, indexMode) + "." + ch;
    } else if (sel >= 160u && sel < 192u) {
        s = KcacheRef(ctx, ctx.kcacheBank1, ctx.kcacheAddr1 * 16u + (sel - 160u), rel, indexMode) + "." + ch;
    } else if (sel >= 256u && sel < 512u) {
        // Relative addresses wrap across the entire 256-register bank.
        *ctx.aluVec4Count = std::max(*ctx.aluVec4Count, rel ? 256u : sel - 255u);
        if (rel) s = std::string(ctx.constPrefix) + ".C[(" + std::to_string(sel - 256u) + " + " + ArIndex(indexMode) + ") & 255]." + ch;
        else     s = std::string(ctx.constPrefix) + ".C[" + std::to_string(sel - 256u) + "]." + ch;
    } else {
        switch (sel) {
        case 248: s = "0.0"; break;
        case 249: s = "1.0"; break;
        case 250: s = "intBitsToFloat(1)"; break;
        case 251: s = "intBitsToFloat(-1)"; break;
        case 252: s = "0.5"; break;
        case 253: s = FloatLit(lit[chan & 3u]); break;
        case 254: s = std::string("PV.") + ch; break;
        case 255: s = "PS"; break;
        default:  s = "0.0"; break;
        }
    }
    if (absFlag) s = "abs(" + s + ")";
    if (neg)     s = "(-(" + s + "))";
    return s;
}

// Replace the @UDECL@ marker left in the uniform block header with the packed U[] array and the
// per-block base / size constants, and record the layout for the renderer's upload.
static void FinalizeUniformDecl(std::string& glsl, const uint32_t bankCount[16], CompiledShader& cs, const char* instance) {
    std::ostringstream d;
    uint32_t total = 0;
    std::ostringstream consts;
    for (uint32_t b = 0; b < 16u; b++) {
        cs.ubOff[b] = total;
        cs.ubCnt[b] = bankCount[b];
        consts << "#define KB" << b << " " << total << "\n#define KS" << b << " " << std::max(bankCount[b], 1u) << "\n";
        total += bankCount[b];
    }
    cs.ubTotal = total;
    d << "  vec4 U[" << std::max(total, 1u) << "];\n} " << instance << ";\n" << consts.str();
    size_t at = glsl.find("@UDECL@\n");
    if (at != std::string::npos) glsl.replace(at, 8, d.str());
}

static void EmitAluClause(std::ostringstream& ss, const console::Bus& bus, uint32_t shaderBase,
                          uint32_t aluQwordAddr, uint32_t aluQwordCount, const AluClauseCtx& ctx) {
    auto I  = [](const std::string& x) { return "floatBitsToInt(" + x + ")"; };
    auto U  = [](const std::string& x) { return "floatBitsToUint(" + x + ")"; };
    auto FI = [](const std::string& x) { return "intBitsToFloat(" + x + ")"; };
    auto FU = [](const std::string& x) { return "uintBitsToFloat(" + x + ")"; };
    uint32_t pos = 0;
    while (pos < aluQwordCount) {
        // Collect one VLIW5 instruction group (1..5 slots ending at last==1)
        struct Slot {
            uint32_t w0, w1;
        };
        Slot slots[5];
        uint32_t nSlots = 0;
        uint32_t maxLitChan = 0;
        bool hasLit = false;

        while (pos < aluQwordCount && nSlots < 5) {
            uint32_t a = shaderBase + (aluQwordAddr + pos) * 8u;
            uint32_t w0 = ReadShaderWord(bus, a);
            uint32_t w1 = ReadShaderWord(bus, a + 4u);
            pos++;
            slots[nSlots++] = {w0, w1};
            uint32_t s0 = w0 & 0x1FFu;
            uint32_t s1 = (w0 >> 13) & 0x1FFu;
            bool isOp3 = ((w1 >> 13) & 0x1Fu) >= 0x08u;
            uint32_t s2 = isOp3 ? (w1 & 0x1FFu) : 0u;
            if (s0 == 253u) { hasLit = true; uint32_t c = (w0 >> 10) & 3u; if (c + 1 > maxLitChan) maxLitChan = c + 1; }
            if (s1 == 253u) { hasLit = true; uint32_t c = (w0 >> 23) & 3u; if (c + 1 > maxLitChan) maxLitChan = c + 1; }
            if (isOp3 && s2 == 253u) { hasLit = true; uint32_t c = (w1 >> 10) & 3u; if (c + 1 > maxLitChan) maxLitChan = c + 1; }
            if (w0 & 0x80000000u) break; // last=1
        }

        // Read inline literal qwords (1 qword for 1..2 channels, 2 qwords for 3..4 channels)
        uint32_t lit[4] = {0, 0, 0, 0};
        if (hasLit) {
            uint32_t litQwords = (maxLitChan > 2) ? 2u : 1u;
            for (uint32_t lq = 0; lq < litQwords && pos < aluQwordCount; lq++) {
                uint32_t a = shaderBase + (aluQwordAddr + pos) * 8u;
                lit[lq * 2 + 0] = ReadShaderWord(bus, a);
                lit[lq * 2 + 1] = ReadShaderWord(bus, a + 4u);
                pos++;
            }
        }

        // DOT4 reduction across the first 4 slots; a 5th slot, if present, is an ordinary scalar (T) op.
        bool isDot4 = false, isMax4 = false;
        if (nSlots >= 4) {
            bool isOp3_0 = ((slots[0].w1 >> 13) & 0x1Fu) >= 0x08u;
            uint32_t op2_0 = (slots[0].w1 >> 7) & 0x7FFu;
            if (!isOp3_0 && (op2_0 == 0x50u || op2_0 == 0x51u)) isDot4 = true;
            // MAX4 (0x53): the largest of the four first sources, reduced the same way.
            if (!isOp3_0 && op2_0 == 0x53u) { isDot4 = true; isMax4 = true; Met("ALU MAX4"); }
        }

        // CUBE (0x52) spans the four vector slots: src0 = (z, z, x, y), src1 = (y, x, z, z) of the direction.
        bool isCube = false;
        if (nSlots >= 4) {
            bool isOp3_0 = ((slots[0].w1 >> 13) & 0x1Fu) >= 0x08u;
            if (!isOp3_0 && ((slots[0].w1 >> 7) & 0x7FFu) == 0x52u) isCube = true;
        }

        ss << "  {\n";
        ss << "    vec4 nxtPV = PV; float nxtPS = PS;\n";
        if (isCube) {
            auto src = [&](uint32_t k, bool second) {
                uint32_t w0 = slots[k].w0, w1 = slots[k].w1;
                return second ? DecodeAluSrc((w0 >> 13) & 0x1FFu, (w0 >> 23) & 3u, (w0 >> 25) & 1u, (w1 & 2u) != 0, (w0 >> 22) & 1u, (w0 >> 26) & 7u, lit, ctx)
                              : DecodeAluSrc(w0 & 0x1FFu, (w0 >> 10) & 3u, (w0 >> 12) & 1u, (w1 & 1u) != 0, (w0 >> 9) & 1u, (w0 >> 26) & 7u, lit, ctx);
            };
            // Result: x = T, y = S (GL cube face conventions, before the divide by |major axis|), z = 2 * major axis, w = face.
            ss << "    vec3 cd = vec3(" << src(1, true) << ", " << src(0, true) << ", " << src(0, false) << "); vec3 ca = abs(cd); vec4 cubeRes;\n";
            ss << "    if (ca.x >= ca.y && ca.x >= ca.z) cubeRes = vec4(-cd.y, (cd.x >= 0.0) ? -cd.z : cd.z, 2.0 * cd.x, (cd.x >= 0.0) ? 0.0 : 1.0);\n";
            ss << "    else if (ca.y >= ca.z) cubeRes = vec4((cd.y >= 0.0) ? cd.z : -cd.z, cd.x, 2.0 * cd.y, (cd.y >= 0.0) ? 2.0 : 3.0);\n";
            ss << "    else cubeRes = vec4(-cd.y, (cd.z >= 0.0) ? cd.x : -cd.x, 2.0 * cd.z, (cd.z >= 0.0) ? 4.0 : 5.0);\n";
        }

        // Track which vector channels were already written in this group to identify the T (scalar) slot
        bool chanUsed[4] = {false, false, false, false};
        struct PendingWrite {
            uint32_t dstGpr;
            uint32_t dstChan;
            std::string tmpName;
            bool isTrans;
            bool writeMask;
            uint32_t predSel;
            bool isDot;
            bool isMova;
            bool dstRel = false;      // DST_REL: the destination register number is indexed like a source
            uint32_t indexMode = 0;
        };
        std::vector<PendingWrite> writes;
        std::string dotTerms[4];
        PendingWrite dotWrite{0, 0, "", false, false, 0, true, false};
        uint32_t dotOmod = 0;
        bool dotClamp = false;

        for (uint32_t k = 0; k < nSlots; k++) {
            uint32_t w0 = slots[k].w0, w1 = slots[k].w1;
            uint32_t s0Sel = w0 & 0x1FFu, s0Chan = (w0 >> 10) & 3u; bool s0Neg = (w0 >> 12) & 1u; bool s0Rel = (w0 >> 9) & 1u;
            uint32_t s1Sel = (w0 >> 13) & 0x1FFu, s1Chan = (w0 >> 23) & 3u; bool s1Neg = (w0 >> 25) & 1u; bool s1Rel = (w0 >> 22) & 1u;
            uint32_t indexMode = (w0 >> 26) & 7u;
            uint32_t predSel = (w0 >> 29) & 3u; // 2 = run when predicate clear, 3 = run when set
            uint32_t op3 = (w1 >> 13) & 0x1Fu;
            bool isOp3 = (op3 >= 0x08u);
            uint32_t dstGpr = (w1 >> 21) & 0x7Fu;
            uint32_t dstChan = (w1 >> 29) & 3u;
            bool clampFlag = (w1 >> 31) != 0;

            if (isCube && k < 4u) {
                chanUsed[dstChan] = true;
                writes.push_back({dstGpr, dstChan, std::string("cubeRes.") + ChanChar(dstChan), false, ((w1 >> 4) & 1u) != 0, predSel, false, false});
                continue;
            }
            if (isDot4 && k < 4u) {
                bool s0Abs = (w1 & 1u) != 0, s1Abs = (w1 & 2u) != 0;
                std::string a = DecodeAluSrc(s0Sel, s0Chan, s0Neg, s0Abs, s0Rel, indexMode, lit, ctx);
                std::string b = DecodeAluSrc(s1Sel, s1Chan, s1Neg, s1Abs, s1Rel, indexMode, lit, ctx);
                dotTerms[k] = isMax4 ? a : "(" + a + " * " + b + ")";
                chanUsed[k] = true;
                if (k == 0u) { dotOmod = (w1 >> 5) & 3u; dotClamp = clampFlag; dotWrite.predSel = predSel; }
                if ((w1 >> 4) & 1u) {
                    dotWrite.writeMask = true;
                    dotWrite.dstGpr = dstGpr;
                    dotWrite.dstChan = dstChan;
                    dotWrite.dstRel = ((w1 >> 28) & 1u) != 0; dotWrite.indexMode = indexMode;
                }
                if (k == 3u) {
                    std::string expr = "(" + dotTerms[0] + " + " + dotTerms[1] + " + " + dotTerms[2] + " + " + dotTerms[3] + ")";
                    if (isMax4) expr = "max(max(" + dotTerms[0] + ", " + dotTerms[1] + "), max(" + dotTerms[2] + ", " + dotTerms[3] + "))";
                    if (dotOmod == 1) expr = "(" + expr + " * 2.0)";
                    else if (dotOmod == 2) expr = "(" + expr + " * 4.0)";
                    else if (dotOmod == 3) expr = "(" + expr + " * 0.5)";
                    if (dotClamp) expr = "clamp(" + expr + ", 0.0, 1.0)";
                    ss << "    float dotRes = " << expr << ";\n";
                    dotWrite.tmpName = "dotRes";
                    writes.push_back(dotWrite);
                }
                continue;
            }

            // The scalar (transcendental) unit takes the 5th slot, or a slot whose channel is already taken.
            bool isTrans = (k == 4u) || chanUsed[dstChan];
            bool isMova = false;

            std::string expr = "0.0";
            bool writeMask = true;
            uint32_t omod = 0;

            if (isOp3) {
                uint32_t s2Sel = w1 & 0x1FFu, s2Chan = (w1 >> 10) & 3u; bool s2Neg = (w1 >> 12) & 1u; bool s2Rel = (w1 >> 9) & 1u;
                std::string a = DecodeAluSrc(s0Sel, s0Chan, s0Neg, false, s0Rel, indexMode, lit, ctx);
                std::string b = DecodeAluSrc(s1Sel, s1Chan, s1Neg, false, s1Rel, indexMode, lit, ctx);
                std::string c = DecodeAluSrc(s2Sel, s2Chan, s2Neg, false, s2Rel, indexMode, lit, ctx);
                if (((w1 >> 28) & 1u) && ((w0 >> 26) & 7u) == 4u) Met("loop-relative register");
                switch (op3) {
                case 0x0C: expr = "MULLIT(" + a + ", " + b + ", " + c + ")"; Met("ALU MUL_LIT"); break;
                case 0x0D: expr = "(MULLIT(" + a + ", " + b + ", " + c + ") * 2.0)"; Met("ALU MUL_LIT"); break;
                case 0x0E: expr = "(MULLIT(" + a + ", " + b + ", " + c + ") * 4.0)"; Met("ALU MUL_LIT"); break;
                case 0x0F: expr = "(MULLIT(" + a + ", " + b + ", " + c + ") * 0.5)"; Met("ALU MUL_LIT"); break;
                case 0x10: case 0x14: expr = "(" + a + " * " + b + " + " + c + ")"; break;
                case 0x11: case 0x15: expr = "((" + a + " * " + b + " + " + c + ") * 2.0)"; break;
                case 0x12: case 0x16: expr = "((" + a + " * " + b + " + " + c + ") * 4.0)"; break;
                case 0x13: case 0x17: expr = "((" + a + " * " + b + " + " + c + ") * 0.5)"; break;
                case 0x18: expr = "((" + a + " == 0.0) ? " + b + " : " + c + ")"; break;
                case 0x19: expr = "((" + a + " > 0.0) ? " + b + " : " + c + ")"; break;
                case 0x1A: expr = "((" + a + " >= 0.0) ? " + b + " : " + c + ")"; break;
                case 0x1C: expr = "((floatBitsToInt(" + a + ") == 0) ? " + b + " : " + c + ")"; break;
                case 0x1D: expr = "((floatBitsToInt(" + a + ") > 0) ? " + b + " : " + c + ")"; break;
                case 0x1E: expr = "((floatBitsToInt(" + a + ") >= 0) ? " + b + " : " + c + ")"; break;
                default: { // 0x08-0x0B are the double-precision multiply-adds
                    char nm[80]; std::snprintf(nm, sizeof(nm), "ALU three-source opcode 0x%02x (result 0)", op3);
                    NotModelled(nm); expr = "0.0"; break;
                }
                }
            } else {
                uint32_t op2 = (w1 >> 7) & 0x7FFu;
                bool s0Abs = (w1 & 1u) != 0;
                bool s1Abs = (w1 & 2u) != 0;
                writeMask = ((w1 >> 4) & 1u) != 0;
                omod = (w1 >> 5) & 3u;
                std::string a = DecodeAluSrc(s0Sel, s0Chan, s0Neg, s0Abs, s0Rel, indexMode, lit, ctx);
                std::string b = DecodeAluSrc(s1Sel, s1Chan, s1Neg, s1Abs, s1Rel, indexMode, lit, ctx);
                // R700 opcodes 0x60..0x79 exist only in the scalar unit and always write PS
                if (op2 >= 0x60u && op2 <= 0x79u && !(op2 >= 0x70u && op2 <= 0x72u)) isTrans = true; // shifts run on any unit
                std::string ks = std::to_string(k);
                switch (op2) {
                case 0x00: expr = "(" + a + " + " + b + ")"; break;
                case 0x01: case 0x02: expr = "(" + a + " * " + b + ")"; break;
                case 0x03: case 0x05: expr = "max(" + a + ", " + b + ")"; break;
                case 0x04: case 0x06: expr = "min(" + a + ", " + b + ")"; break;
                case 0x08: expr = "((" + a + " == " + b + ") ? 1.0 : 0.0)"; break;
                case 0x09: expr = "((" + a + " > " + b + ") ? 1.0 : 0.0)"; break;
                case 0x0A: expr = "((" + a + " >= " + b + ") ? 1.0 : 0.0)"; break;
                case 0x0B: expr = "((" + a + " != " + b + ") ? 1.0 : 0.0)"; break;
                case 0x0C: expr = FI("(" + a + " == " + b + ") ? -1 : 0"); break; // SETE_DX10
                case 0x0D: expr = FI("(" + a + " > "  + b + ") ? -1 : 0"); break;
                case 0x0E: expr = FI("(" + a + " >= " + b + ") ? -1 : 0"); break;
                case 0x0F: expr = FI("(" + a + " != " + b + ") ? -1 : 0"); break;
                case 0x10: expr = "fract(" + a + ")"; break;
                case 0x11: expr = "trunc(" + a + ")"; break;
                case 0x12: expr = "ceil(" + a + ")"; break;
                case 0x13: expr = "roundEven(" + a + ")"; break;
                case 0x14: expr = "floor(" + a + ")"; break;
                // The address register takes floor(x + 0.5), floor(x) or the integer, held to -256..255.
                case 0x15: expr = FI("int(clamp(floor(" + a + " + 0.5), -256.0, 255.0))"); isMova = true; break; // MOVA
                case 0x16: expr = FI("int(clamp(floor(" + a + "), -256.0, 255.0))"); isMova = true; break;       // MOVA_FLOOR
                case 0x18: expr = FI("clamp(" + I(a) + ", -256, 255)"); isMova = true; break;                    // MOVA_INT
                case 0x19: expr = a; break; // MOV
                case 0x1A: continue;        // NOP
                case 0x1E: case 0x1F:
                case 0x20: case 0x21: case 0x22: case 0x23:
                case 0x24: case 0x25: case 0x26: case 0x27:
                case 0x28: case 0x29: case 0x2A: case 0x2B:
                case 0x42: case 0x43: case 0x44: case 0x45:
                case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
                    // The predicate instructions. Each gives a condition; when it holds the predicate is "execute"
                    // and the result is 0.0, otherwise "skip" and the result is 1.0 (as the chip's instruction-set
                    // document has it: the result is a count of the conditions that failed, which the _PUSH,
                    // _INV, _POP and _RESTORE forms keep up so that nested conditions need no stack).
                    std::string cond, skipVal = "1.0";
                    switch (op2) {
                    case 0x20: cond = "(" + a + " == " + b + ")"; break;
                    case 0x21: cond = "(" + a + " > "  + b + ")"; break;
                    case 0x22: cond = "(" + a + " >= " + b + ")"; break;
                    case 0x23: cond = "(" + a + " != " + b + ")"; break;
                    case 0x1E: cond = "(" + U(a) + " > "  + U(b) + ")"; break;
                    case 0x1F: cond = "(" + U(a) + " >= " + U(b) + ")"; break;
                    case 0x42: cond = "(" + I(a) + " == " + I(b) + ")"; break;
                    case 0x43: cond = "(" + I(a) + " > "  + I(b) + ")"; break;
                    case 0x44: cond = "(" + I(a) + " >= " + I(b) + ")"; break;
                    case 0x45: cond = "(" + I(a) + " != " + I(b) + ")"; break;
                    // PRED_SET_INV: a count of 1 becomes "execute"; 0 becomes 1; any other stays.
                    case 0x24: cond = "(" + a + " == 1.0)"; skipVal = "((" + a + " == 0.0) ? 1.0 : " + a + ")"; break;
                    // PRED_SET_POP: leaves src1 levels. The document's text for the remaining count reads
                    // "Result = Result"; src0 - src1 is taken (ASSUMPTION).
                    case 0x25: cond = "(" + a + " <= " + b + ")"; skipVal = "(" + a + " - " + b + ")"; break;
                    case 0x26: cond = "false"; skipVal = "FLT_MAXV"; break;                 // PRED_SET_CLR
                    case 0x27: cond = "(" + a + " == 0.0)"; skipVal = a; break;             // PRED_SET_RESTORE
                    // The _PUSH forms: src1 against zero, and only while the count in src0 is zero; else one more level.
                    case 0x28: cond = "(" + b + " == 0.0 && " + a + " == 0.0)"; skipVal = "(" + a + " + 1.0)"; break;
                    case 0x29: cond = "(" + b + " > 0.0 && "  + a + " == 0.0)"; skipVal = "(" + a + " + 1.0)"; break;
                    case 0x2A: cond = "(" + b + " >= 0.0 && " + a + " == 0.0)"; skipVal = "(" + a + " + 1.0)"; break;
                    case 0x2B: cond = "(" + b + " != 0.0 && " + a + " == 0.0)"; skipVal = "(" + a + " + 1.0)"; break;
                    case 0x4A: cond = "(" + I(b) + " == 0 && " + a + " == 0.0)"; skipVal = "(" + a + " + 1.0)"; break;
                    case 0x4B: cond = "(" + I(b) + " > 0 && "  + a + " == 0.0)"; skipVal = "(" + a + " + 1.0)"; break;
                    case 0x4C: cond = "(" + I(b) + " >= 0 && " + a + " == 0.0)"; skipVal = "(" + a + " + 1.0)"; break;
                    case 0x4D: cond = "(" + I(b) + " != 0 && " + a + " == 0.0)"; skipVal = "(" + a + " + 1.0)"; break;
                    case 0x4E: cond = "(" + I(b) + " < 0 && "  + a + " == 0.0)"; skipVal = "(" + a + " + 1.0)"; break;
                    case 0x4F: cond = "(" + I(b) + " <= 0 && " + a + " == 0.0)"; skipVal = "(" + a + " + 1.0)"; break;
                    }
                    if (op2 >= 0x24u && op2 <= 0x2Bu) Met("ALU PRED_SET_INV/POP/CLR/RESTORE/_PUSH");
                    if (op2 >= 0x4Au && op2 <= 0x4Fu) Met("ALU PRED_SET*_PUSH_INT");
                    bool updExec = ((w1 >> 2) & 1u) != 0;
                    bool updPred = ((w1 >> 3) & 1u) != 0;
                    ss << "    bool pc" << ks << " = " << cond << ";\n";
                    if (updPred) ss << "    pred = pc" << ks << ";\n";
                    if (updExec) ss << "    activeMask = activeMask && pc" << ks << ";\n";
                    expr = "(pc" + ks + " ? 0.0 : " + skipVal + ")";
                    break;
                }
                // The kill instructions: the pixel is dropped when the comparison holds; the result is 1.0 then, else 0.0.
                case 0x2C: case 0x2D: case 0x2E: case 0x2F: case 0x40: case 0x41:
                case 0x46: case 0x47: case 0x48: case 0x49: {
                    std::string cond;
                    switch (op2) {
                    case 0x2C: cond = a + " == " + b; break;
                    case 0x2D: cond = a + " > "  + b; break;
                    case 0x2E: cond = a + " >= " + b; break;
                    case 0x2F: cond = a + " != " + b; break;
                    case 0x40: cond = U(a) + " > "  + U(b); break;
                    case 0x41: cond = U(a) + " >= " + U(b); break;
                    case 0x46: cond = I(a) + " == " + I(b); break;
                    case 0x47: cond = I(a) + " > "  + I(b); break;
                    case 0x48: cond = I(a) + " >= " + I(b); break;
                    case 0x49: cond = I(a) + " != " + I(b); break;
                    }
                    if (op2 >= 0x40u) Met("ALU KILL*_INT/_UINT");
                    ss << "    bool kc" << ks << " = (" << cond << ");\n";
                    if (ctx.isPixelShader) ss << "    if (kc" << ks << ") discard;\n";
                    expr = "(kc" + ks + " ? 1.0 : 0.0)";
                    break;
                }
                case 0x30: expr = FI(I(a) + " & " + I(b)); break;
                case 0x31: expr = FI(I(a) + " | " + I(b)); break;
                case 0x32: expr = FI(I(a) + " ^ " + I(b)); break;
                case 0x33: expr = FI("~" + I(a)); break;
                case 0x34: expr = FI(I(a) + " + " + I(b)); break;
                case 0x35: expr = FI(I(a) + " - " + I(b)); break;
                case 0x36: expr = FI("max(" + I(a) + ", " + I(b) + ")"); break;
                case 0x37: expr = FI("min(" + I(a) + ", " + I(b) + ")"); break;
                case 0x38: expr = FU("max(" + U(a) + ", " + U(b) + ")"); break;
                case 0x39: expr = FU("min(" + U(a) + ", " + U(b) + ")"); break;
                case 0x3A: expr = FI("(" + I(a) + " == " + I(b) + ") ? -1 : 0"); break;
                case 0x3B: expr = FI("(" + I(a) + " > "  + I(b) + ") ? -1 : 0"); break;
                case 0x3C: expr = FI("(" + I(a) + " >= " + I(b) + ") ? -1 : 0"); break;
                case 0x3D: expr = FI("(" + I(a) + " != " + I(b) + ") ? -1 : 0"); break;
                case 0x3E: expr = FI("(" + U(a) + " > "  + U(b) + ") ? -1 : 0"); break;
                case 0x3F: expr = FI("(" + U(a) + " >= " + U(b) + ") ? -1 : 0"); break;
                case 0x60: expr = a; isMova = true; break; // MOVA_GPR_INT (the document has no text for it; taken as MOVA_INT without the clamp: ASSUMPTION)
                case 0x61: expr = "exp2(" + a + ")"; break;                                                  // EXP_IEEE
                // _CLAMPED: an infinite result becomes the largest float of that sign. _FF: it becomes zero.
                case 0x62: expr = "CLAMPINF(log2(" + a + "))"; break;                                        // LOG_CLAMPED
                case 0x63: expr = "log2(" + a + ")"; break;                                                  // LOG_IEEE
                case 0x64: expr = "CLAMPINF(1.0 / " + a + ")"; break;                                        // RECIP_CLAMPED
                case 0x65: expr = "FFINF(1.0 / " + a + ")"; Met("ALU RECIP_FF"); break;                      // RECIP_FF
                case 0x66: expr = "(1.0 / " + a + ")"; break;                                                // RECIP_IEEE
                case 0x67: expr = "CLAMPINF(inversesqrt(" + a + "))"; break;                                 // RECIPSQRT_CLAMPED
                case 0x68: expr = "FFINF(inversesqrt(" + a + "))"; Met("ALU RECIPSQRT_FF"); break;           // RECIPSQRT_FF
                case 0x69: expr = "inversesqrt(" + a + ")"; break;                                           // RECIPSQRT_IEEE
                case 0x6A: expr = "sqrt(" + a + ")"; break;                                                  // SQRT_IEEE
                case 0x6B: expr = FI("F2I(" + a + ")"); break;                                               // FLT_TO_INT (towards zero)
                case 0x6C: expr = "float(" + I(a) + ")"; break;                                              // INT_TO_FLT
                case 0x6D: expr = "float(" + U(a) + ")"; break;                                              // UINT_TO_FLT
                // SIN / COS: the R600 document gives the input as radians in -pi..pi; the public driver for the
                // R700 family feeds it turns in -0.5..0.5, and that is what is taken here (ASSUMPTION for this chip).
                case 0x6E: expr = "sin((" + a + ") * 6.2831853)"; Met("ALU SIN/COS"); break;
                case 0x6F: expr = "cos((" + a + ") * 6.2831853)"; Met("ALU SIN/COS"); break;
                case 0x70: expr = FI(I(a) + " >> (" + I(b) + " & 31)"); break;                               // ASHR_INT
                case 0x71: expr = FU(U(a) + " >> (" + U(b) + " & 31u)"); break;                              // LSHR_INT
                case 0x72: expr = FI(I(a) + " << (" + I(b) + " & 31)"); break;                               // LSHL_INT
                case 0x73: expr = FI(I(a) + " * " + I(b)); break;                                            // MULLO_INT
                case 0x74:
                    ss << "    int mh" << ks << " = MULHI_I(" << I(a) << ", " << I(b) << ");\n";
                    expr = FI("mh" + ks); break;                                                             // MULHI_INT
                case 0x75: expr = FU(U(a) + " * " + U(b)); break;                                            // MULLO_UINT
                case 0x76:
                    ss << "    uint mh" << ks << " = MULHI_U(" << U(a) << ", " << U(b) << ");\n";
                    expr = FU("mh" + ks); break;                                                             // MULHI_UINT
                // RECIP_INT / RECIP_UINT: 2^32 / x as an integer (what a division by multiply-high needs). The
                // document calls the result a "fractional integer" and leaves x = 0 undefined (here: all ones).
                // The signed form is taken as the unsigned one of |x| with the sign put back (ASSUMPTION).
                case 0x77: expr = FI("RCPI(" + I(a) + ")"); Met("ALU RECIP_INT"); break;
                case 0x78: expr = FU("RCPU(" + U(a) + ")"); Met("ALU RECIP_UINT"); break;
                case 0x79: expr = FU("F2U(" + a + ")"); break;                                               // FLT_TO_UINT
                default: {
                    // 0x07, 0x17, 0x1B-0x1D, 0x7A-0x7E are the double-precision instructions; the rest are not in
                    // the R700 table at all.
                    char nm[80]; std::snprintf(nm, sizeof(nm), "ALU two-source opcode 0x%02x (result 0)", op2);
                    NotModelled(nm); expr = "0.0"; break;
                }
                }
                if (op2 >= 0x30u && op2 <= 0x3Fu) Met("ALU integer logic/arithmetic/compare");
                if (op2 >= 0x70u && op2 <= 0x76u) Met("ALU integer shift/multiply");
                if (op2 >= 0x6Bu && op2 <= 0x6Du) Met("ALU FLT_TO_INT/INT_TO_FLT/UINT_TO_FLT");
                if (op2 == 0x15u || op2 == 0x16u || op2 == 0x18u || op2 == 0x60u) Met("ALU MOVA*");
                if (op2 >= 0x0Cu && op2 <= 0x0Fu) Met("ALU SET*_DX10");
            }

            if (omod == 1) expr = "(" + expr + " * 2.0)";
            else if (omod == 2) expr = "(" + expr + " * 4.0)";
            else if (omod == 3) expr = "(" + expr + " * 0.5)";
            if (clampFlag) expr = "clamp(" + expr + ", 0.0, 1.0)";

            if (!isTrans) chanUsed[dstChan] = true;
            std::string tmp = "t" + std::to_string(k);
            ss << "    float " << tmp << " = " << expr << ";\n";
            writes.push_back({dstGpr, dstChan, tmp, isTrans, writeMask, predSel, false, isMova, ((w1 >> 28) & 1u) != 0, indexMode});
        }

        for (const auto& w : writes) {
            const char* guard = (w.predSel == 2u) ? "if (!pred) " : (w.predSel == 3u) ? "if (pred) " : "";
            if (w.isMova) {
                ss << "    " << guard << "AR." << ChanChar(w.dstChan) << " = floatBitsToInt(" << w.tmpName << ");\n";
                continue;
            }
            if (w.isDot) {
                ss << "    " << guard << "nxtPV = vec4(" << w.tmpName << ");\n";
            } else if (w.isTrans) {
                ss << "    " << guard << "nxtPS = " << w.tmpName << ";\n";
            } else {
                ss << "    " << guard << "nxtPV." << ChanChar(w.dstChan) << " = " << w.tmpName << ";\n";
            }
            if (w.writeMask) {
                if (w.dstRel) ss << "    " << guard << "R[clamp(" << w.dstGpr << " + " << ArIndex(w.indexMode) << ", 0, 127)]." << ChanChar(w.dstChan) << " = " << w.tmpName << ";\n";
                else ss << "    " << guard << "R[" << w.dstGpr << "]." << ChanChar(w.dstChan) << " = " << w.tmpName << ";\n";
            }
        }
        ss << "    PV = nxtPV; PS = nxtPS;\n  }\n";
    }
}

static std::string SwizzleVec4(const std::string& v, const uint8_t sel[4]) {
    std::string out = "vec4(";
    for (int i = 0; i < 4; i++) {
        if (i) out += ", ";
        switch (sel[i]) {
        case 0: out += v + ".x"; break;
        case 1: out += v + ".y"; break;
        case 2: out += v + ".z"; break;
        case 3: out += v + ".w"; break;
        case 4: out += "0.0"; break;
        case 5: out += "1.0"; break;
        default: out += "0.0"; break;
        }
    }
    out += ")";
    return out;
}

// A fetch instruction inside a TEX clause that reads a uniform block (buffer ids 0x80 and up) at an
// index taken from a register: how a shader reads one row of a matrix palette (skinning).
// Returns false when the instruction is something else.
static bool EmitUniformFetch(std::ostringstream& ss, uint32_t w0, uint32_t w1, uint32_t w2, const char* constPrefix,
                             uint32_t* bankCount, uint32_t* usedConstMask) {
    if ((w0 & 0x1Fu) != 0u) return false;                 // VTX_INST_FETCH
    const uint32_t bufferId = (w0 >> 8) & 0xFFu;
    if (bufferId < 0x80u || bufferId >= 0x90u) return false;
    const uint32_t bank = bufferId - 0x80u;
    const uint32_t srcGpr = (w0 >> 16) & 0x7Fu, srcSel = (w0 >> 24) & 3u;
    const uint32_t dstGpr = w1 & 0x7Fu;
    const uint32_t offsetVec4 = (w2 & 0xFFFFu) / 16u;
    if (bankCount) bankCount[bank] = std::max(bankCount[bank], kRelBankVec4s);
    if (usedConstMask) *usedConstMask |= (1u << bank);
    const std::string b = std::to_string(bank);
    ss << "  {\n    vec4 f = " << constPrefix << ".U[KB" << b << " + clamp(floatBitsToInt(R[" << srcGpr << "]." << ChanChar(srcSel)
       << ") + " << offsetVec4 << ", 0, KS" << b << " - 1)];\n";
    for (uint32_t c = 0; c < 4u; c++) {
        const uint32_t sel = (w1 >> (9u + c * 3u)) & 7u;
        if (sel == 7u) continue;
        ss << "    R[" << dstGpr << "]." << ChanChar(c) << " = ";
        if (sel < 4u) ss << "f." << ChanChar(sel) << ";\n";
        else ss << (sel == 5u ? "1.0" : "0.0") << ";\n";
    }
    ss << "  }\n";
    return true;
}

// The texture clause. Instruction numbers (R700): 0x03 LD, 0x04 GET_TEXTURE_RESINFO, 0x05 GET_NUMBER_OF_SAMPLES,
// 0x06 GET_LOD, 0x07/0x08 GET_GRADIENTS_H/V, 0x09 GET_LERP_FACTORS, 0x0A KEEP_GRADIENTS, 0x0B/0x0C SET_GRADIENTS_H/V,
// 0x0D PASS, 0x0E SET_CUBEMAP_INDEX, 0x0F FETCH4, 0x10-0x13 SAMPLE / _L / _LB / _LZ, 0x14-0x17 the same with the
// gradients set before (SAMPLE_G...), 0x18-0x1F the same eight with a depth comparison (SAMPLE_C...).
// Level of detail and bias ride in the fourth coordinate; the comparison reference in the fourth too, or in
// the third when the fourth carries a level or bias (from the public driver; the document covers SAMPLE_C only).
static void EmitTexClause(std::ostringstream& ss, const console::Bus& bus, uint32_t shaderBase,
                          uint32_t texQwordAddr, uint32_t texCount, uint32_t& usedTexturesMask,
                          const uint16_t* texDepth, bool vertexStage = false) {
    for (uint32_t i = 0; i < texCount; i++) {
        // Each TEX instruction is 128 bits (2 qwords)
        uint32_t a = shaderBase + (texQwordAddr + i * 2u) * 8u;
        uint32_t w0 = ReadShaderWord(bus, a + 0);
        uint32_t w1 = ReadShaderWord(bus, a + 4);
        uint32_t w2 = ReadShaderWord(bus, a + 8);
        uint32_t texInst = w0 & 0x1Fu;
        uint32_t resId   = (w0 >> 8) & 0xFFu;
        uint32_t srcGpr  = (w0 >> 16) & 0x7Fu;
        uint32_t dstGpr  = w1 & 0x7Fu;
        // SRC_REL / DST_REL: the register number is relative to the loop index.
        const bool srcRel = ((w0 >> 23) & 1u) != 0, dstRel = ((w1 >> 7) & 1u) != 0;
        if (srcRel || dstRel) Met("loop-relative register in a texture instruction");
        const std::string srcReg = srcRel ? "R[clamp(" + std::to_string(srcGpr) + " + aL, 0, 127)]" : "R[" + std::to_string(srcGpr) + "]";
        const std::string dstReg = dstRel ? "R[clamp(" + std::to_string(dstGpr) + " + aL, 0, 127)]" : "R[" + std::to_string(dstGpr) + "]";
        uint8_t dstSel[4] = {
            uint8_t((w1 >> 9) & 7u), uint8_t((w1 >> 12) & 7u),
            uint8_t((w1 >> 15) & 7u), uint8_t((w1 >> 18) & 7u)
        };
        uint8_t srcSel[4] = {
            uint8_t((w2 >> 20) & 7u), uint8_t((w2 >> 23) & 7u),
            uint8_t((w2 >> 26) & 7u), uint8_t((w2 >> 29) & 7u)
        };
        uint32_t slot = resId & 15u;
        const std::string smpIdx = std::to_string((w2 >> 15) & 15u); // SAMPLER_ID
        const std::string slotStr = std::to_string(slot);
        const bool cube = texDepth && texDepth[slot] == 0x100u;
        const bool arr = texDepth && (texDepth[slot] & 0x200u) && !vertexStage;
        const bool vol = texDepth && texDepth[slot] > 1u && texDepth[slot] < 0x100u;
        // Textures and samplers are separate objects (FinalizeResources declares them); a sampling call joins them.
        const std::string t2 = "T2_" + slotStr, tc = "TC_" + slotStr, ta = "TA_" + slotStr, smp = "S_" + smpIdx;
        const std::string c2 = "sampler2D(" + t2 + ", " + smp + ")", ca2 = "sampler2DArray(" + ta + ", " + smp + ")";
        const std::string layers = arr ? std::to_string((texDepth[slot] & 0xFFu) - 1u) + ".0" : "0.0";
        ss << "  // tex op 0x" << std::hex << texInst << std::dec << " resource " << resId << "\n";

        // Instructions that fetch nothing.
        if (texInst == 0x0Au) continue; // KEEP_GRADIENTS
        if (texInst == 0x0Du || texInst == 0x0Eu || texInst == 0x00u || texInst == 0x01u || texInst == 0x02u) {
            char nm[64]; std::snprintf(nm, sizeof(nm), "texture-clause instruction 0x%02x (skipped)", texInst);
            NotModelled(nm); // PASS, SET_CUBEMAP_INDEX (cube arrays), vertex fetches from anything but a uniform block
            continue;
        }
        usedTexturesMask |= (1u << slot);

        const std::string raw = SwizzleVec4(srcReg, srcSel);
        std::string coord = raw;
        // COORD_TYPE_X/Y clear = unnormalized (texel) coordinates
        // Normalised coordinates go through TSUV: a render target sampled as a texture can be larger
        // than the image in it (tile padding), so the renderer supplies a per-slot scale and clamp.
        const bool pixelCoords = ((w1 >> 28) & 3u) != 3u;
        if (pixelCoords) {
            std::string sz = "vec2(textureSize(" + t2 + ", 0))";
            std::string dx = ((w1 >> 28) & 1u) ? "1.0" : sz + ".x";
            std::string dy = ((w1 >> 29) & 1u) ? "1.0" : sz + ".y";
            coord = "(" + coord + " / vec4(" + dx + ", " + dy + ", 1.0, 1.0))";
        }
        auto uvOf = [&](const std::string& c) {
            return pixelCoords ? "(" + c + ").xy" : "TSUV(" + slotStr + ", (" + c + ").xy)";
        };
        const std::string gradScale = pixelCoords ? "vec2(1.0)" : "ts.s[" + slotStr + "].xy";
        // TEX_WORD2 offsets are signed five-bit values with one fractional bit.
        // The host is given texel offsets so that the displacement follows the selected mip.
        auto texelOffset = [](uint32_t bits) { return (int((bits & 31u) ^ 16u) - 16) >> 1; };
        const int ox = texelOffset(w2), oy = texelOffset(w2 >> 5);
        const std::string xy = (ox || oy) ? "ivec2(" + std::to_string(ox) + ", " + std::to_string(oy) + ")" : "";
        if (!xy.empty()) Met("texture instruction with a texel offset");
        // LOD_BIAS: a constant bias in the instruction, signed with four fractional bits.
        const int biasBits = int(((w1 >> 21) & 0x7Fu) ^ 0x40u) - 0x40;
        char biasStr[32]; std::snprintf(biasStr, sizeof(biasStr), "%.4f", biasBits / 16.0);

        bool opened = false;
        if (texInst == 0x0Bu || texInst == 0x0Cu) {
            // SET_GRADIENTS_H / _V: the coordinate's change per pixel across and down, for the SAMPLE_G that follows.
            ss << "  " << (texInst == 0x0Bu ? "tgH" : "tgV") << " = " << coord << ";\n";
            Met("texture SET_GRADIENTS_H/V");
            continue;
        } else if (texInst == 0x04u) {
            // GET_TEXTURE_RESINFO: width, height, depth (or layers) and number of mip levels, as integers, for the
            // mip level given as an integer in the first coordinate (ASSUMPTION: the first; one public emulator
            // reads it from the fourth). The host's texture can be wider than the guest's (padding): the scale
            // the renderer supplies takes that out.
            Met("texture GET_TEXTURE_RESINFO");
            ss << "  {\n    int rl = clamp(floatBitsToInt((" << raw << ").x), 0, 15);\n";
            if (cube) {
                ss << "    ivec2 rs = max(textureSize(" << tc << ", 0) >> rl, ivec2(1));\n"
                   << "    int rd = 1; int rm = textureQueryLevels(" << tc << ");\n";
            } else if (arr) {
                ss << "    ivec2 rs = max(ivec2(floor(vec2(textureSize(" << ta << ", 0).xy) * ts.s[" << slotStr << "].xy + 0.5)) >> rl, ivec2(1));\n"
                   << "    int rd = textureSize(" << ta << ", 0).z; int rm = textureQueryLevels(" << ta << ");\n";
            } else if (vol) { // slices side by side in one host texture
                ss << "    ivec2 rs = max(ivec2(textureSize(" << t2 << ", 0).x / " << texDepth[slot] << ", textureSize(" << t2 << ", 0).y) >> rl, ivec2(1));\n"
                   << "    int rd = max(" << texDepth[slot] << " >> rl, 1); int rm = textureQueryLevels(" << t2 << ");\n";
            } else {
                ss << "    ivec2 rs = max(ivec2(floor(vec2(textureSize(" << t2 << ", 0)) * ts.s[" << slotStr << "].xy + 0.5)) >> rl, ivec2(1));\n"
                   << "    int rd = 1; int rm = textureQueryLevels(" << t2 << ");\n";
            }
            ss << "    vec4 s = vec4(intBitsToFloat(rs.x), intBitsToFloat(rs.y), intBitsToFloat(rd), intBitsToFloat(rm));\n";
            opened = true;
        } else if (texInst == 0x05u || texInst == 0x09u) {
            NotModelled(texInst == 0x05u ? "texture GET_NUMBER_OF_SAMPLES (1 given)" : "texture GET_LERP_FACTORS (0 given)");
            ss << "  {\n    vec4 s = vec4(" << (texInst == 0x05u ? "intBitsToFloat(1)" : "0.0") << ");\n";
            opened = true;
        } else if (texInst == 0x06u) {
            // GET_LOD: the computed level of detail in x, the level after the sampler's clamp in y.
            Met("texture GET_LOD");
            if (vertexStage || cube || vol) {
                NotModelled("texture GET_LOD in a vertex shader or on a cube / 3D texture (0 given)");
                ss << "  {\n    vec4 s = vec4(0.0);\n";
            } else {
                // textureQueryLod: x the level the sampler's clamp gives, y the computed one.
                ss << "  {\n    vec2 ua = " << uvOf(coord) << ";\n"
                   << "    vec2 lq = textureQueryLod(" << (arr ? ca2 : c2) << ", ua);\n"
                   << "    vec4 s = vec4(lq.y, lq.x, lq.y, lq.x);\n";
            }
            opened = true;
        } else if (texInst == 0x07u || texInst == 0x08u) {
            // GET_GRADIENTS_H / _V: the coordinate's change per pixel. (The host's rows run the same way as the guest's
            // here; a draw the renderer turns upside down would have the sign of V wrong: not handled.)
            Met("texture GET_GRADIENTS_H/V");
            if (vertexStage) ss << "  {\n    vec4 s = vec4(0.0);\n";
            else ss << "  {\n    vec4 s = " << (texInst == 0x07u ? "dFdx(" : "dFdy(") << coord << ");\n";
            opened = true;
        } else if (texInst == 0x03u) {
            // LD: one texel, no filtering. Integer x, y, layer (z) and mip level (w); outside the texture reads 0.
            Met("texture LD (texel fetch)");
            ss << "  {\n    vec4 lr = " << raw << "; ivec2 lp = ivec2(floatBitsToInt(lr.x), floatBitsToInt(lr.y))"
               << (xy.empty() ? "" : " + " + xy) << "; int ll = floatBitsToInt(lr.w);\n";
            if (cube) {
                NotModelled("texture LD from a cube texture (0 given)");
                ss << "    vec4 s = vec4(0.0);\n";
            } else if (vol) {
                ss << "    int lw = textureSize(" << t2 << ", 0).x / " << texDepth[slot] << "; int lz = floatBitsToInt(lr.z);\n"
                   << "    bool lin = ll == 0 && lp.x >= 0 && lp.y >= 0 && lp.x < lw && lp.y < textureSize(" << t2 << ", 0).y && lz >= 0 && lz < " << texDepth[slot] << ";\n"
                   << "    vec4 s = lin ? texelFetch(" << t2 << ", ivec2(lp.x + lz * lw, lp.y), 0) : vec4(0.0);\n";
            } else {
                const std::string t = arr ? ta : t2;
                ss << "    bool lin = ll >= 0 && ll < textureQueryLevels(" << t << ");\n"
                   << "    int lu = lin ? ll : 0;\n"
                   << "    lin = lin && lp.x >= 0 && lp.y >= 0 && lp.x < textureSize(" << t << ", lu).x && lp.y < textureSize(" << t << ", lu).y;\n";
                if (arr) ss << "    int lz = floatBitsToInt(lr.z); lin = lin && lz >= 0 && lz < textureSize(" << ta << ", 0).z;\n"
                            << "    vec4 s = lin ? texelFetch(" << ta << ", ivec3(lp, lz), lu) : vec4(0.0);\n";
                else     ss << "    vec4 s = lin ? texelFetch(" << t2 << ", lp, lu) : vec4(0.0);\n";
            }
            opened = true;
        } else if (texInst < 0x0Fu) {
            char nm[64]; std::snprintf(nm, sizeof(nm), "texture-clause instruction 0x%02x (skipped)", texInst);
            NotModelled(nm);
            continue;
        }

        // The sampling instructions. How the level is chosen:
        const uint32_t lodKind = texInst & 3u;                      // 0 computed, 1 given (_L), 2 computed + bias (_LB), 3 level zero (_LZ)
        const bool grad = texInst >= 0x14u && (texInst & 4u) != 0u; // SAMPLE_G / SAMPLE_C_G families
        const bool compare = texInst >= 0x18u;
        if (!opened && texInst >= 0x10u) {
            static const char* const kNames[16] = { "SAMPLE", "SAMPLE_L", "SAMPLE_LB", "SAMPLE_LZ", "SAMPLE_G", "SAMPLE_G_L", "SAMPLE_G_LB", "SAMPLE_G_LZ",
                                                    "SAMPLE_C", "SAMPLE_C_L", "SAMPLE_C_LB", "SAMPLE_C_LZ", "SAMPLE_C_G", "SAMPLE_C_G_L", "SAMPLE_C_G_LB", "SAMPLE_C_G_LZ" };
            if (texInst != 0x10u) Met(std::string("texture ") + kNames[texInst - 0x10u] + (vertexStage ? " (vertex shader)" : ""));
        }
        // The sampling call for a 2D or layered texture: `sampler` joined, at coordinate `at`.
        auto sample = [&](const std::string& sampler, const std::string& at) -> std::string {
            const std::string off = xy.empty() ? "" : ", " + xy;
            const std::string o = xy.empty() ? "" : "Offset";
            if (lodKind == 1u) return "textureLod" + o + "(" + sampler + ", " + at + ", cs.w" + off + ")";
            if (lodKind == 3u || (vertexStage && !grad)) // (no derivatives in a vertex shader: the base level)
                return "textureLod" + o + "(" + sampler + ", " + at + ", 0.0" + off + ")";
            if (grad && lodKind == 2u) // gradients and a bias: the bias scales the gradients
                return "textureGrad" + o + "(" + sampler + ", " + at + ", tgH.xy * " + gradScale + " * exp2(cs.w + " + biasStr + "), tgV.xy * " + gradScale +
                       " * exp2(cs.w + " + biasStr + ")" + off + ")";
            if (grad) return "textureGrad" + o + "(" + sampler + ", " + at + ", tgH.xy * " + gradScale + ", tgV.xy * " + gradScale + off + ")";
            if (lodKind == 2u) return "texture" + o + "(" + sampler + ", " + at + off + ", cs.w + " + biasStr + ")";
            if (biasBits != 0) { Met("texture instruction with a constant LOD bias"); return "texture" + o + "(" + sampler + ", " + at + off + ", " + biasStr + ")"; }
            return "texture" + o + "(" + sampler + ", " + at + off + ")";
        };
        auto gather = [&](const std::string& sampler, const std::string& at) {
            return xy.empty() ? "textureGather(" + sampler + ", " + at + ")" : "textureGatherOffset(" + sampler + ", " + at + ", " + xy + ")";
        };

        if (opened) {
        } else if (compare && !cube && !vertexStage) {
            // SAMPLE_C family: compare the reference with the stored depth and return the
            // result, filtered over the bilinear footprint when the sampler filters (percentage-closer).
            // The level-of-detail variants are all taken at level 0 (depth maps have one level here).
            const uint32_t si = (w2 >> 15) & 15u;
            const bool refZ = (lodKind == 1u || lodKind == 2u);
            ss << "  {\n    vec4 ca = " << coord << "; float fn = ts.c[" << (si >> 2) << "][" << (si & 3u) << "];\n";
            ss << "    vec2 ua = " << (pixelCoords ? std::string("ca.xy") : "TSUV(" + slotStr + ", ca.xy)") << ";\n";
            if (arr) ss << "    float la = clamp(floor(ca.z + 0.5), 0.0, " << layers << ");\n";
            ss << "    vec4 g = " << (arr ? gather(ca2, "vec3(ua, la)") : gather(c2, "ua")) << ";\n";
            ss << "    vec2 fr = fract(ua * vec2(textureSize(" << (arr ? ta : t2) << ", 0).xy) - 0.5);\n";
            ss << "    vec4 s = vec4(PCF4(CMP4(" << (refZ ? "ca.z" : "ca.w") << ", g, fn), fr, fn));\n";
        } else if (texInst == 0x0Fu && !cube) {
            // FETCH4: the four texels of the bilinear footprint (first component), unfiltered; shadow-map
            // shaders compare them one by one. Component order as the host's gather gives them:
            // (0,1) (1,1) (1,0) (0,0). The chip's own order has not been checked against hardware.
            if (arr) {
                ss << "  {\n    vec4 ca = " << coord << "; float la = clamp(floor(ca.z + 0.5), 0.0, " << layers << ");\n";
                ss << "    vec4 s = " << gather(ca2, "vec3(" + (pixelCoords ? std::string("ca.xy") : "TSUV(" + slotStr + ", ca.xy)") + ", la)") << ";\n";
            } else {
                ss << "  {\n    vec4 s = " << gather(c2, uvOf(coord)) << ";\n";
            }
        } else if (cube) {
            // Cubemap: the shader has already run the CUBE op, so the coordinate is (s + 1, t + 1, face).
            // Rebuild the direction for a real cube texture (faces +X -X +Y -Y +Z -Z) so mip levels and
            // filtering across face edges work. (Sampler 15 is the renderer's own, trilinear.)
            if (grad) NotModelled("explicit gradients on a cube texture (level computed by the host)");
            const std::string cc = "samplerCube(" + tc + ", S_15)";
            ss << "  {\n    vec4 cs = " << coord << "; float fc = clamp(floor(cs.z + 0.5), 0.0, 5.0);\n";
            ss << "    float sc = 2.0 * (cs.x - 1.0) - 1.0; float tc = 2.0 * (cs.y - 1.0) - 1.0;\n";
            ss << "    vec3 cd = fc < 0.5 ? vec3(1.0, -tc, -sc) : fc < 1.5 ? vec3(-1.0, -tc, sc) : fc < 2.5 ? vec3(sc, 1.0, tc)\n"
                  "            : fc < 3.5 ? vec3(sc, -1.0, -tc) : fc < 4.5 ? vec3(sc, -tc, 1.0) : vec3(-sc, -tc, -1.0);\n";
            if (lodKind == 1u) ss << "    vec4 s = textureLod(" << cc << ", cd, cs.w);\n";
            else if (lodKind == 3u || vertexStage) ss << "    vec4 s = textureLod(" << cc << ", cd, 0.0);\n";
            else if (lodKind == 2u) ss << "    vec4 s = texture(" << cc << ", cd, cs.w + " << biasStr << ");\n";
            else ss << "    vec4 s = texture(" << cc << ", cd);\n";
        } else if (arr) {
            // 2D array: the third coordinate is the layer number, rounded to nearest.
            ss << "  {\n    vec4 cs = " << coord << "; float la = clamp(floor(cs.z + 0.5), 0.0, " << layers << ");\n";
            ss << "    vec4 s = " << sample(ca2, "vec3(" + (pixelCoords ? std::string("cs.xy") : "TSUV(" + slotStr + ", cs.xy)") + ", la)") << ";\n";
        } else if (vol) {
            // 3D texture: the renderer uploads the slices side by side in one 2D atlas (slice z at
            // u in [z, z+1) / depth); filter trilinearly by blending the two nearest slices. Always the base level,
            // with the renderer's own clamped sampler (15).
            const std::string ct = "sampler2D(" + t2 + ", S_15)";
            ss << "  {\n    vec3 c3 = (" << coord << ").xyz; float D3 = " << texDepth[slot] << ".0;\n";
            ss << "    vec2 ts3 = vec2(textureSize(" << t2 << ", 0)); float w3 = ts3.x / D3;\n";
            ss << "    float u3 = clamp(c3.x, 0.5 / w3, 1.0 - 0.5 / w3); float v3 = clamp(c3.y, 0.5 / ts3.y, 1.0 - 0.5 / ts3.y);\n";
            ss << "    float zf = clamp(c3.z * D3 - 0.5, 0.0, D3 - 1.0); float z0 = floor(zf); float z1 = min(z0 + 1.0, D3 - 1.0);\n";
            ss << "    vec4 s = mix(textureLod(" << ct << ", vec2((u3 + z0) / D3, v3), 0.0), textureLod(" << ct
               << ", vec2((u3 + z1) / D3, v3), 0.0), zf - z0);\n";
        } else {
            ss << "  {\n    vec4 cs = " << coord << ";\n";
            ss << "    vec4 s = " << sample(c2, pixelCoords ? std::string("cs.xy") : "TSUV(" + slotStr + ", cs.xy)") << ";\n";
        }
        for (int c = 0; c < 4; c++) {
            if (dstSel[c] == 7u) continue; // MASK
            ss << "    " << dstReg << "." << ChanChar(c) << " = ";
            if (dstSel[c] < 4u) ss << "s." << ChanChar(dstSel[c]) << ";\n";
            else if (dstSel[c] == 4u) ss << "0.0;\n";
            else if (dstSel[c] == 5u) ss << "1.0;\n";
            else ss << "0.0;\n";
        }
        ss << "  }\n";
    }
}

// The register an export reads: RW_REL (word 0 bit 22) makes its number relative to the loop index.
static std::string ExportReg(uint32_t w0, uint32_t gpr) {
    if ((w0 >> 22) & 1u) { Met("loop-relative register in an export"); return "R[clamp(" + std::to_string(gpr) + " + aL, 0, 127)]"; }
    return "R[" + std::to_string(gpr) + "]";
}

// ---- The geometry stage's rings (see the note in shader.h) ----
// MEM_RING: registers into the ring the program writes, at ARRAY_BASE dwords from the start of its own part
// (one vertex's for the vertex program, one primitive's for the geometry program), with TYPE 1 moved on by
// INDEX_GPR.x elements of ELEM_SIZE + 1 dwords. `ringO` and `ringN` are the start and length of that part.
static void EmitRingWrite(std::ostringstream& ss, uint32_t w0, uint32_t w1) {
    const uint32_t base = w0 & 0x1FFFu, gpr = (w0 >> 15) & 0x7Fu, indexGpr = (w0 >> 23) & 0x7Fu, elem = ((w0 >> 30) & 3u) + 1u;
    const uint32_t compMask = (w1 >> 12) & 0xFu, burst = ((w1 >> 17) & 0xFu) + 1u;
    ss << "      if (activeMask) {\n        uint ri = ";
    if ((w0 >> 13) & 1u) { Met("MEM_RING with an index register"); ss << "floatBitsToUint(R[" << indexGpr << "].x) * " << elem << "u;\n"; }
    else ss << "0u;\n";
    for (uint32_t b = 0; b < burst; b++)
        for (uint32_t c = 0; c < std::min(elem, 4u); c++) {
            if (!(compMask & (1u << c))) continue;
            const uint32_t dw = base + b * elem + c;
            ss << "        if (ri + " << dw << "u < ringN) ringOut[ringO + ri + " << dw << "u] = floatBitsToUint(" << ExportReg(w0, gpr + b) << "."
               << ChanChar(c) << ");\n";
        }
    ss << "      }\n";
}

// A fetch from buffer 0x9F, the ring before this program: the register holds a place in dwords (the driver
// library gives the buffer a stride of 4), OFFSET bytes are added. The bits are taken as they are.
static bool EmitRingFetch(std::ostringstream& ss, uint32_t w0, uint32_t w1, uint32_t w2) {
    if ((w0 & 0x1Fu) != 0u || ((w0 >> 8) & 0xFFu) != 0x9Fu) return false; // VTX_INST_FETCH, BUFFER_ID
    const uint32_t srcGpr = (w0 >> 16) & 0x7Fu, srcSel = (w0 >> 24) & 3u, dstGpr = w1 & 0x7Fu;
    const uint32_t fmt = (w1 >> 22) & 0x3Fu;
    uint32_t comps = 4;
    if (!((w1 >> 21) & 1u)) { // else the buffer's own format, four floats
        switch (fmt) {
        case 13: case 14: comps = 1; break;          // 32, 32_FLOAT
        case 29: case 30: comps = 2; break;          // 32_32
        case 34: case 35: comps = 4; break;          // 32_32_32_32
        case 47: case 48: comps = 3; break;          // 32_32_32
        default: NotModelled("geometry ring fetch of format " + std::to_string(fmt) + " (taken as four 32-bit values)"); break;
        }
    }
    auto reg = [](uint32_t n, bool rel) { return rel ? "R[clamp(" + std::to_string(n) + " + aL, 0, 127)]" : "R[" + std::to_string(n) + "]"; };
    ss << "  {\n    uint ra = floatBitsToUint(" << reg(srcGpr, (w0 >> 23) & 1u) << "." << ChanChar(srcSel) << ") + " << ((w2 & 0xFFFFu) / 4u) << "u;\n";
    ss << "    uvec4 rv = uvec4(0u);\n";
    for (uint32_t c = 0; c < comps; c++) ss << "    if (ra + " << c << "u < ringInN) rv." << ChanChar(c) << " = ringIn[ra + " << c << "u];\n";
    for (uint32_t c = 0; c < 4u; c++) {
        const uint32_t sel = (w1 >> (9u + c * 3u)) & 7u;
        if (sel == 7u) continue;
        ss << "    " << reg(dstGpr, (w1 >> 7) & 1u) << "." << ChanChar(c) << " = ";
        if (sel < 4u) ss << (sel < comps ? std::string("uintBitsToFloat(rv.") + ChanChar(sel) + ")" : std::string(sel == 3u ? "1.0" : "0.0")) << ";\n";
        else ss << (sel == 5u ? "1.0" : "0.0") << ";\n";
    }
    ss << "  }\n";
    return true;
}

// What the passes are told; the renderer fills it (GeometryParams in shader.h) and hands it over as push constants.
static const char* const kGeoDecl =
    "layout(push_constant) uniform GeoParams { uint esItem, vertItem, maxVerts, perPrim, vertices, prims, firstPrim, ringInN, perOut, count; } gp;\n"
    "#define GEO_NONE 0xFFFFFFFEu\n";

// EMIT_VERTEX: the vertex just written is the next of the current strip. The strip is turned into a list on the
// way: entry n of the primitive's part of the index list is the line or triangle that vertex n completes, or
// GEO_NONE when it completes none. Every second triangle of a strip has its first two vertices exchanged.
static const char* const kGeoEmit =
    "{ if (emitN < gp.maxVerts) { uint v = primO * gp.maxVerts + emitN; uint at = v * gp.perOut; run++;\n"
    "        if (gp.perOut == 3u) { bool ok = run >= 3u; bool odd = (run & 1u) == 0u;\n"
    "          idxOut[at] = ok ? (odd ? v - 1u : v - 2u) : GEO_NONE; idxOut[at + 1u] = ok ? (odd ? v - 2u : v - 1u) : GEO_NONE; idxOut[at + 2u] = ok ? v : GEO_NONE;\n"
    "        } else if (gp.perOut == 2u) { bool ok = run >= 2u; idxOut[at] = ok ? v - 1u : GEO_NONE; idxOut[at + 1u] = ok ? v : GEO_NONE;\n"
    "        } else idxOut[at] = v;\n"
    "        emitN++; } } ";

// ---- Control flow -------------------------------------------------------------------------------------------
// The chip runs a program for many pixels at once and keeps, for each, whether it is active; conditions and
// loops switch pixels off and on again instead of branching, and a jump is taken only when no pixel is left
// active. Here a program runs for one pixel (or vertex), so that state is one flag and the stack of saved flags:
//   activeMask   the pixel is active
//   hold         why it is inactive beyond the current branch: 2 until the end of this loop pass (continue),
//                3 until the loop is left (break); while set, popping the stack does not reactivate it
//   maskStack/sp the saved flags (the chip's stack is 32 deep)
//   ld, lp*      the loops being run: stack level, remaining count, saved and stepped loop index (aL)
// From the R600 instruction-set document unless marked.

struct CfScan {
    uint32_t end = 0;      // the last control-flow instruction that belongs to the program
    bool loops = false;
    bool calls = false;
};

// Finds the program's end and whether it can go backwards. A program ends at the instruction marked
// END_OF_PROGRAM; subroutines (reached by CALL, left by RETURN) can lie after it.
static CfScan ScanCf(const console::Bus& bus, uint32_t base) {
    CfScan r;
    uint32_t maxTarget = 0;
    bool ended = false;
    for (uint32_t cf = 0; cf < kMaxCf; cf++) {
        const uint32_t w0 = ReadShaderWord(bus, base + cf * 8u);
        const uint32_t w1 = ReadShaderWord(bus, base + cf * 8u + 4u);
        r.end = cf;
        if ((w1 >> 29) & 1u) continue; // an ALU clause: no end mark
        const uint32_t cfInst = (w1 >> 23) & 0x7Fu;
        if (cfInst >= 0x04u && cfInst <= 0x09u) r.loops = true;
        if (cfInst == 0x12u) { r.calls = true; maxTarget = std::max(maxTarget, w0 & 0x3FFFFFu); }
        if ((w1 >> 21) & 1u) ended = true;
        if (ended && cf >= maxTarget && (((w1 >> 21) & 1u) || cfInst == 0x14u)) break;
    }
    return r;
}

struct FlowCtx {
    CfScan scan;
    bool pixel = false;
    uint32_t stage = 0;                // 0 pixel, 1 vertex: which of the loop and boolean constants are this program's
    const uint32_t* cfConst = nullptr; // SQ_LOOP_CONST_0.. (3 x 32 words: pixel, vertex, geometry), then SQ_BOOL_CONST_0..2
    uint64_t cfUse = 0;                // constants the translation was made with: bit n loop constant n, bit 32 the booleans
};

static std::string Pops(uint32_t n) {
    std::string s;
    for (uint32_t i = 0; i < n; i++) s += "if (sp > 0) { --sp; if (hold == 0) activeMask = maskStack[min(sp, 31)]; } ";
    return s;
}
static const char* const kPush = "maskStack[min(sp, 31)] = activeMask; sp++; ";
// ELSE: the pixels that were active at the matching push and are not now become active, and the reverse.
static const char* const kElse = "{ bool parent = (sp > 0) ? maskStack[min(sp - 1, 31)] : true; if (hold == 0) activeMask = parent && !activeMask; } ";

// The COND field of a control-flow instruction: which pixels pass.
static std::string CfCond(FlowCtx& f, uint32_t w1) {
    const uint32_t c = (w1 >> 8) & 3u, k = (w1 >> 3) & 31u;
    if (c == 0u) return "activeMask";
    if (c == 1u) return "false";
    // 2 BOOL, 3 NOT_BOOL: by bit CF_CONST of the stage's boolean constant register. The register's value is
    // built into the translation (and into its key).
    f.cfUse |= 1ull << 32;
    Met("control flow conditional on a boolean constant");
    const bool bit = f.cfConst && ((f.cfConst[96u + f.stage] >> k) & 1u);
    return (bit == (c == 2u)) ? "activeMask" : "false";
}

static void FlowDecls(std::ostringstream& ss, const CfScan& scan) {
    ss << "  bool activeMask = true; bool pred = true; bool maskStack[32]; int sp = 0; int hold = 0; ivec4 AR = ivec4(0); int aL = 0;\n";
    ss << "  vec4 tgH = vec4(0.0); vec4 tgV = vec4(0.0);\n"; // gradients set by SET_GRADIENTS_H / _V
    if (scan.loops) ss << "  int ld = 0; int lpSp[8]; int lpCnt[8]; int lpAL[8]; int lpInc[8];\n";
    if (scan.calls) ss << "  int callSp = 0; int callRet[32];\n";
    ss << "  int cfPc = 0;\n";
    // Each control-flow instruction is a guarded straight-line block, in program order, so going forward costs
    // nothing. A program that can go backwards (loops, calls) runs the chain again from the top for each backward
    // step. The bound stops a loop that never ends (LOOP_START_DX10 with no break): a host limit, not the chip's.
    if (scan.loops || scan.calls) ss << "  for (int cfGuard = 0; cfGuard < 65536 && cfPc >= 0; cfGuard++) {\n";
}

// The control-flow instructions that only steer. Returns false for any other instruction.
static bool EmitFlowCf(std::ostringstream& ss, FlowCtx& f, uint32_t cf, uint32_t w0, uint32_t w1) {
    const uint32_t cfInst = (w1 >> 23) & 0x7Fu;
    const uint32_t target = w0 & 0x3FFFFFu;
    const uint32_t popCnt = w1 & 7u;
    const std::string jump = "cfPc = " + std::to_string(target) + "; break; ";
    switch (cfInst) {
    case 0x00: // NOP
    case 0x1A: // WAIT_ACK
        return true;
    case 0x04:   // LOOP_START
    case 0x06:   // LOOP_START_DX10 ("stack manipulations are the same"; taken as the same in all else: ASSUMPTION)
    case 0x07: { // LOOP_START_NO_AL: the loop index is neither saved nor set
        // Loop constant CF_CONST: count in bits 0-11, first loop index in 12-23, step (signed) in 24-31. Its value
        // is built into the translation (and into its key).
        const uint32_t k = (w1 >> 3) & 31u;
        const uint32_t v = f.cfConst ? f.cfConst[f.stage * 32u + k] : 0u;
        f.cfUse |= 1ull << k;
        const uint32_t count = v & 0xFFFu, init = (v >> 12) & 0xFFFu;
        const int inc = int(int8_t(v >> 24));
        Met(cfInst == 0x04u ? "LOOP_START" : cfInst == 0x06u ? "LOOP_START_DX10" : "LOOP_START_NO_AL");
        // No pixel enters when the count is zero or none is active: then to ADDR, the instruction after the loop's end.
        if (count == 0u) { ss << "      { " << Pops(popCnt) << jump << "}\n"; return true; }
        ss << "      if (!(" << CfCond(f, w1) << ") || ld >= 8) { " << Pops(popCnt) << jump << "}\n";
        ss << "      " << kPush << "\n";
        ss << "      lpSp[ld] = sp; lpCnt[ld] = " << count << "; lpAL[ld] = aL; lpInc[ld] = " << (cfInst == 0x07u ? 0 : inc) << "; ";
        if (cfInst != 0x07u) ss << "aL = " << init << "; ";
        ss << "ld++;\n";
        return true;
    }
    case 0x05: // LOOP_END: the stack goes back to the loop's level; pixels that continued are active again; the
               // loop repeats (to ADDR, the instruction after its start) while the count lasts and the pixel has
               // not broken out, else the loop's entry is popped. The loop index steps at each repeat (ASSUMPTION:
               // the document does not say at which end of the loop).
        ss << "      if (ld > 0) {\n"
              "        sp = lpSp[ld - 1];\n"
              "        if (hold == 2) hold = 0;\n"
              "        if (hold == 0 && --lpCnt[ld - 1] != 0) { activeMask = true; aL += lpInc[ld - 1]; " << jump << "}\n"
              "        ld--; hold = 0; sp--; activeMask = maskStack[min(sp, 31)]; aL = lpAL[ld];\n"
              "      }\n";
        return true;
    case 0x08: // LOOP_CONTINUE
    case 0x09: // LOOP_BREAK: the passing pixels are inactive to the end of this pass / of the loop; with none left
               // the stack goes back to the loop's level and control to ADDR, the loop's end (POP_COUNT is ignored)
        Met(cfInst == 0x08u ? "LOOP_CONTINUE" : "LOOP_BREAK");
        ss << "      if (ld > 0 && (" << CfCond(f, w1) << ")) { hold = " << (cfInst == 0x08u ? 2 : 3)
           << "; activeMask = false; sp = lpSp[ld - 1]; " << jump << "}\n";
        return true;
    case 0x0A: // JUMP: taken when no pixel passes, popping POP_COUNT entries
        ss << "      if (!(" << CfCond(f, w1) << ")) { " << Pops(popCnt) << jump << "}\n";
        return true;
    case 0x0B: // PUSH: as JUMP when no pixel passes; else the state is pushed
        Met("CF PUSH");
        ss << "      if (!(" << CfCond(f, w1) << ")) { " << Pops(popCnt) << jump << "}\n";
        ss << "      " << kPush << "\n";
        return true;
    case 0x0C: // PUSH_ELSE: "always pushes", then as ELSE (written from that one line of the document)
        Met("CF PUSH_ELSE");
        ss << "      " << kPush << kElse << "\n";
        ss << "      if (!activeMask) { " << Pops(popCnt) << jump << "}\n";
        return true;
    case 0x0D: // ELSE
        ss << "      " << kElse << "\n";
        ss << "      if (!activeMask) { " << Pops(popCnt) << jump << "}\n";
        return true;
    case 0x0E: // POP: never jumps. (A count of zero is taken as one, as this translator always has.)
        ss << "      " << Pops(popCnt ? popCnt : 1u) << "\n";
        return true;
    // POP_JUMP, POP_PUSH, POP_PUSH_ELSE: the document lists them without text. Taken by their names: the pop,
    // then the other instruction (ASSUMPTION).
    case 0x0F:
        Met("CF POP_JUMP");
        ss << "      " << Pops(popCnt) << "\n      if (!(" << CfCond(f, w1) << ")) { " << jump << "}\n";
        return true;
    case 0x10:
        Met("CF POP_PUSH");
        ss << "      " << Pops(popCnt) << "\n      if (!(" << CfCond(f, w1) << ")) { " << jump << "}\n      " << kPush << "\n";
        return true;
    case 0x11:
        Met("CF POP_PUSH_ELSE");
        ss << "      " << Pops(popCnt) << kPush << kElse << "\n      if (!activeMask) { " << jump << "}\n";
        return true;
    case 0x12: // CALL: not taken when no pixel passes or the call stack is full
        Met("CF CALL");
        ss << "      if ((" << CfCond(f, w1) << ") && callSp < 32) { callRet[callSp++] = " << (cf + 1u) << "; " << jump << "}\n";
        return true;
    case 0x14: // RETURN. Outside a subroutine it does nothing here, as before.
        if (f.scan.calls) ss << "      if (callSp > 0) { cfPc = callRet[--callSp]; break; }\n";
        return true;
    case 0x18: // KILL: the passing pixels are dropped
        Met("CF KILL");
        if (f.pixel) ss << "      if (" << CfCond(f, w1) << ") discard;\n";
        return true;
    case 0x19: // END_PROGRAM
        ss << "      cfPc = -1; break;\n";
        return true;
    default:
        return false;
    }
}

// An ALU clause and what its control-flow instruction does around it.
static void EmitAluCf(std::ostringstream& ss, FlowCtx& f, const console::Bus& bus, uint32_t base, uint32_t w0, uint32_t w1,
                      AluClauseCtx& actx) {
    const uint32_t aluInst = (w1 >> 26) & 0xFu;
    actx.kcacheBank0 = (w0 >> 22) & 0xFu;
    actx.kcacheBank1 = (w0 >> 26) & 0xFu;
    actx.kcacheMode0 = (w0 >> 30) & 3u;
    actx.kcacheMode1 = w1 & 3u;
    actx.kcacheAddr0 = (w1 >> 2) & 0xFFu;
    actx.kcacheAddr1 = (w1 >> 10) & 0xFFu;
    const uint32_t addr  = w0 & 0x3FFFFFu;
    const uint32_t count = ((w1 >> 18) & 0x7Fu) + 1u;
    const bool loopExit = (aluInst == 0xDu || aluInst == 0xEu);
    if (aluInst == 0x9u) ss << "      " << kPush << "\n"; // ALU_PUSH_BEFORE
    if (loopExit) ss << "      bool wasActive = activeMask;\n";
    ss << "      if (activeMask) {\n";
    EmitAluClause(ss, bus, base, addr, count, actx);
    ss << "      }\n";
    switch (aluInst) {
    case 0x8: case 0x9: break;
    case 0xA: ss << "      " << Pops(1) << "\n"; break; // ALU_POP_AFTER
    case 0xB: ss << "      " << Pops(2) << "\n"; break; // ALU_POP2_AFTER
    case 0xD: // ALU_CONTINUE
    case 0xE: // ALU_BREAK: the pixels the clause's predicate instruction switched off continue / break; the
              // others go on ("equivalent to PUSH, ALU, ELSE, CONTINUE, POP"). No jump: the clause has no address for one.
        Met(aluInst == 0xDu ? "ALU_CONTINUE" : "ALU_BREAK");
        if (f.scan.loops) ss << "      if (wasActive && !activeMask && ld > 0) hold = " << (aluInst == 0xDu ? 2 : 3) << ";\n";
        else NotModelled("ALU_BREAK / ALU_CONTINUE outside a loop");
        break;
    case 0xF: // ALU_ELSE_AFTER: the clause, then an ELSE; nothing pushed or popped. The document says three
              // different things about it. This is what the Wii U Menu's programs need: they chain
              // ALU_PUSH_BEFORE (condition), ALU_ELSE_AFTER (body), ALU_PUSH_BEFORE, ALU_ELSE_AFTER ... and pop
              // once for every push at the end: if / else if / else without jumps.
        Met("ALU_ELSE_AFTER");
        ss << "      " << kElse << "\n";
        break;
    default: {
        char nm[64]; std::snprintf(nm, sizeof(nm), "ALU clause kind 0x%x (run as a plain clause)", aluInst);
        NotModelled(nm);
        break;
    }
    }
}

// Mixes the loop and boolean constants a translation was made with into its key.
static uint64_t MixCfConsts(uint64_t key, uint64_t use, const uint32_t* cfConst, uint32_t stage) {
    for (uint32_t n = 0; n < 33u; n++) {
        if (!(use & (1ull << n))) continue;
        const uint32_t v = cfConst ? cfConst[n < 32u ? stage * 32u + n : 96u + stage] : 0u;
        key = HashWords(&v, 1, key ^ (0x4C4F4F50ull + n));
    }
    return key;
}

} // anonymous namespace

// Shared prelude of every translated program (GLSL 4.50 for Vulkan, compiled to SPIR-V by the renderer).
static const char* const kGlslPrelude =
    "#version 450\n"
    // textureSize, texelFetch and textureQueryLevels on a texture without a sampler.
    "#extension GL_EXT_samplerless_texture_functions : require\n"
    "#define FLT_MAXV 3.402823466e+38\n"
    // Results of the _CLAMPED and _FF instruction forms, tested on the bits so that no compiler setting can drop the test.
    "float CLAMPINF(float x) { uint b = floatBitsToUint(x); return (b & 0x7FFFFFFFu) == 0x7F800000u ? uintBitsToFloat((b & 0x80000000u) | 0x7F7FFFFFu) : x; }\n"
    "float FFINF(float x) { uint b = floatBitsToUint(x); return (b & 0x7FFFFFFFu) == 0x7F800000u ? uintBitsToFloat(b & 0x80000000u) : x; }\n"
    // MUL_LIT (the specular term of a lighting instruction): src0 * src1, unless src1 is the clamped logarithm
    // of zero or src2 is not positive.
    "float MULLIT(float a, float b, float c) {\n"
    "  uint bb = floatBitsToUint(b), cb = floatBitsToUint(c);\n"
    "  bool bad = bb == 0xFF7FFFFFu || bb == 0xFF800000u || (bb & 0x7FFFFFFFu) > 0x7F800000u || (cb & 0x7FFFFFFFu) > 0x7F800000u || c <= 0.0;\n"
    "  return bad ? -FLT_MAXV : a * b;\n"
    "}\n"
    // Conversions to integer go towards zero; out of range and not-a-number are held to the ends and to 0 here
    // (the document does not say what the chip gives; the host's own conversion is undefined there).
    "int F2I(float x) { return isnan(x) ? 0 : x >= 2147483648.0 ? 0x7FFFFFFF : x <= -2147483648.0 ? int(0x80000000u) : int(x); }\n"
    "uint F2U(float x) { return !(x > 0.0) ? 0u : x >= 4294967296.0 ? 0xFFFFFFFFu : uint(x); }\n"
    "uint RCPU(uint x) { if (x <= 1u) return 0xFFFFFFFFu; uint q = 0xFFFFFFFFu / x; return q + ((0xFFFFFFFFu - q * x + 1u) == x ? 1u : 0u); }\n"
    "int RCPI(int x) { uint r = RCPU(uint(abs(x))); return x < 0 ? -int(r) : int(r); }\n"
    "int MULHI_I(int a, int b) { int hi, lo; imulExtended(a, b, hi, lo); return hi; }\n"
    "uint MULHI_U(uint a, uint b) { uint hi, lo; umulExtended(a, b, hi, lo); return hi; }\n"
    // Depth comparison of the SAMPLE_C instructions: reference against stored depth, by the sampler's
    // DEPTH_COMPARE_FUNCTION (0 never, 1 less, 2 equal, 3 less-or-equal, 4 greater, 5 not equal,
    // 6 greater-or-equal, 7 always). g holds the four texels of the bilinear footprint in gather order.
    "vec4 CMP4(float r, vec4 g, float fn) {\n"
    "  int f = int(fn) & 7; vec4 rr = vec4(r);\n"
    "  bvec4 b = f == 1 ? lessThan(rr, g) : f == 2 ? equal(rr, g) : f == 3 ? lessThanEqual(rr, g) : f == 4 ? greaterThan(rr, g)\n"
    "          : f == 5 ? notEqual(rr, g) : f == 6 ? greaterThanEqual(rr, g) : bvec4(f == 7);\n"
    "  return vec4(b);\n"
    "}\n"
    "float PCF4(vec4 p, vec2 f, float fn) {\n"
    "  if (fn < 8.0) f = step(vec2(0.5), f);\n" // point filter: the nearest of the four
    "  return mix(mix(p.w, p.z, f.x), mix(p.x, p.y, f.x), f.y);\n"
    "}\n";

// The renderer's descriptor set (one for both stages; see host/gpu/vk_renderer_impl.h): constants and texture
// scales are storage buffers, textures and samplers one binding each, declared only where the program uses them.
static constexpr uint32_t kBindPsConsts = 0, kBindVsConsts = 1, kBindPsScale = 2, kBindVsScale = 3, kBindRop = 4;
static constexpr uint32_t kBindTex2D = 16, kBindTexCube = 32, kBindTexArr = 48, kBindSampler = 64, kBindVsTex = 80, kBindVsSampler = 96;
// The geometry stage's and stream-out's buffers: the converted vertices (and per-instance records), the two rings, the
// index list a geometry program writes, the stream-out records, and an index list read (input primitives, or the
// vertices to run a stream-out program for).
static constexpr uint32_t kBindVin = 112, kBindVinst = 113, kBindRingIn = 114, kBindRingOut = 115, kBindIdxOut = 116, kBindRecords = 117,
                          kBindList = 118;

// Replaces the @TEX@ marker with declarations of the textures (T2_n, TC_n, TA_n) and samplers (S_n) the program
// names, and records them for the renderer.
static void FinalizeResources(std::string& src, CompiledShader& cs, bool vertexStage) {
    const size_t marker = src.find("@TEX@");
    if (marker == std::string::npos) return;
    auto scan = [&](const char* prefix) {
        uint32_t mask = 0;
        const size_t n = std::strlen(prefix);
        for (size_t pos = marker; (pos = src.find(prefix, pos)) != std::string::npos; pos += n) {
            if (pos > 0 && (std::isalnum(static_cast<unsigned char>(src[pos - 1])) || src[pos - 1] == '_')) continue;
            unsigned v = 0;
            auto r = std::from_chars(src.data() + pos + n, src.data() + src.size(), v);
            if (r.ec == std::errc{} && v < 16u) mask |= 1u << v;
        }
        return mask;
    };
    cs.tex2DMask = scan("T2_");
    cs.texCubeMask = vertexStage ? 0u : scan("TC_");
    cs.texArrMask = vertexStage ? 0u : scan("TA_");
    cs.samplerMask = scan("S_");
    std::ostringstream d;
    auto declare = [&](uint32_t mask, uint32_t binding, const char* type, const char* name) {
        for (uint32_t i = 0; i < 16u; i++)
            if (mask & (1u << i)) d << "layout(set = 0, binding = " << (binding + i) << ") uniform " << type << " " << name << i << ";\n";
    };
    declare(cs.tex2DMask, vertexStage ? kBindVsTex : kBindTex2D, "texture2D", "T2_");
    declare(cs.texCubeMask, kBindTexCube, "textureCube", "TC_");
    declare(cs.texArrMask, kBindTexArr, "texture2DArray", "TA_");
    declare(cs.samplerMask, vertexStage ? kBindVsSampler : kBindSampler, "sampler", "S_");
    src.replace(marker, 5, d.str());
}

const CompiledShader* R700ShaderCompiler::GetVertexShader(const console::Bus& bus, uint32_t vsPhysAddr, uint32_t fsPhysAddr, const uint32_t* vtxSemantic,
                                                          const uint32_t* vsOutId, uint32_t screenDims, uint32_t streamOut, bool flipY,
                                                          const uint32_t* cfConst, GeometryRole role, uint32_t pointSize,
                                                          uint64_t vtxPointSize) {
    if (vsPhysAddr == 0) return nullptr;
    const bool esRole = role == GeometryRole::VertexToRing, gsRole = role == GeometryRole::Geometry, copyRole = role == GeometryRole::Copy;
    const uint32_t cfStage = gsRole ? 2u : 1u; // whose loop and boolean constants
    // Hash first 64 words of VS + fsPhysAddr
    uint32_t hdr[64];
    for (uint32_t i = 0; i < 64; i++) hdr[i] = ReadShaderWord(bus, vsPhysAddr + i * 4u);
    uint64_t key = HashWords(hdr, 64, uint64_t(vsPhysAddr) ^ (uint64_t(fsPhysAddr) << 32));
    if (vtxSemantic) key = HashWords(vtxSemantic, 32, key);
    if (vsOutId) key = HashWords(vsOutId, 10, key ^ 0x5653u);
    if (screenDims) key = HashWords(&screenDims, 1, key ^ 0x5343u);
    if (streamOut) key ^= 0x53544F5554ull * streamOut;
    if (flipY) key ^= 0x464C495059ull;
    if (pointSize) key = HashWords(&pointSize, 1, key ^ 0x50535Aull);
    if (vtxPointSize) key = (key ^ 0x565053ull) * 1099511628211ull + vtxPointSize;
    if (role != GeometryRole::None) key = (key ^ 0x47454Full) * 1099511628211ull + uint64_t(role);
    // A program with loops or conditions on boolean constants is translated for the values those registers hold.
    const uint64_t baseKey = key;
    if (auto u = cfUse_.find(baseKey); u != cfUse_.end()) key = MixCfConsts(key, u->second, cfConst, cfStage);
    auto it = vsCache_.find(key);
    if (it != vsCache_.end()) return it->second.valid ? &it->second : nullptr;

    CompiledShader cs;
    uint32_t bankCount[16] = {};
    cs.stage = ShaderStage::Vertex;
    // The geometry stage's first two programs and stream-out run as compute programs (see GeometryRole in shader.h);
    // the copy program of a geometry draw is its vertex program.
    const bool compute = esRole || gsRole || streamOut != 0u;
    cs.stage = compute ? ShaderStage::Compute : ShaderStage::Vertex;
    if (!gsRole && !copyRole) cs.attribs = DecodeFetchShader(bus, fsPhysAddr, vtxSemantic);

    std::ostringstream ss;
    // The renderer feeds at most 16 attributes (interleaved vec4s in vertex buffer 0, per-instance ones in buffer 1;
    // a compute program reads the same records from storage buffers).
    const size_t nIn = std::min<size_t>(cs.attribs.size(), 16u);
    bool anyInst = false;
    for (size_t i = 0; i < nIn; i++) anyInst |= cs.attribs[i].perInstance;
    ss << kGlslPrelude;
    if (compute) ss << "layout(local_size_x = 64) in;\n";
    ss << "layout(std430, set = 0, binding = " << kBindVsScale << ") readonly buffer TexScale { vec4 s[16]; vec4 x; vec4 c[4]; } ts;\n"
          "#define TSUV(i, uv) min((uv) * ts.s[i].xy, ts.s[i].zw)\n";
    ss << "layout(std430, set = 0, binding = " << kBindVsConsts << ") readonly buffer VsConsts {\n";
    ss << "  vec4 C[256];\n";
    ss << "@UDECL@\n";
    ss << "@TEX@";
    if (role != GeometryRole::None || streamOut) ss << kGeoDecl;
    auto buffer = [&](uint32_t binding, const char* access, const char* block, const char* decl) {
        ss << "layout(std430, set = 0, binding = " << binding << ") " << access << "buffer " << block << " { " << decl << "[]; };\n";
    };
    const bool readsVertices = esRole || (streamOut && !copyRole);
    if (readsVertices && nIn) buffer(kBindVin, "readonly ", "VIn", "vec4 vin");
    if (readsVertices && anyInst) buffer(kBindVinst, "readonly ", "VInst", "vec4 vinst");
    if (gsRole || copyRole) buffer(kBindRingIn, "readonly ", "RingIn", "uint ringIn");
    if (esRole || gsRole) buffer(kBindRingOut, "", "RingOut", "uint ringOut");
    if (gsRole) buffer(kBindIdxOut, "", "IdxOut", "uint idxOut");
    if (streamOut) buffer(kBindRecords, "", "Records", "uint records");
    if (gsRole) buffer(kBindList, "readonly ", "Prims", "uint prims");
    else if (streamOut) buffer(kBindList, "readonly ", "List", "uint list");
    if (!compute) {
        if (!copyRole)
            for (size_t i = 0; i < nIn; i++) ss << "layout(location = " << i << ") in vec4 a" << i << ";\n";
        // Invariant: titles draw a depth pre-pass and then shade with an EQUAL depth test, using two different
        // vertex programs that compute the position with the same instructions. On the chip both give the same
        // bits; the host compiler must not be free to round them differently (see also `precise` below).
        ss << "invariant gl_Position;\n";
        for (int i = 0; i < 16; i++) ss << "layout(location = " << i << ") out vec4 o" << i << ";\n";
    }
    ss << "void main() {\n";
    // vtxId, instId: the vertex and instance the program runs for (register 0, below).
    if (esRole) { // over (vertex, instance): writes the vertex's part of the first ring
        ss << "  uint vtxId = gl_GlobalInvocationID.x, instId = gl_GlobalInvocationID.y;\n"
              "  if (vtxId >= gp.vertices) return;\n"
              "  uint ringN = gp.esItem, ringO = (instId * gp.vertices + vtxId) * gp.esItem;\n";
    } else if (gsRole) { // over the primitives of this pass: the primitive's part of the second ring and of the index list
        ss << "  uint primO = gl_GlobalInvocationID.x;\n"
              "  if (primO >= gp.count) return;\n"
              "  uint ringInN = gp.ringInN, ringN = gp.maxVerts * gp.vertItem, ringO = primO * ringN;\n"
              "  uint primN = (gp.firstPrim + primO) % gp.prims, instN = (gp.firstPrim + primO) / gp.prims;\n"
              "  uint emitN = 0u, run = 0u; uint off[6] = {0u, 0u, 0u, 0u, 0u, 0u};\n"
              "  for (uint i = 0u; i < gp.perPrim; i++) off[i] = (instN * gp.vertices + prims[primN * gp.perPrim + i]) * gp.esItem;\n";
    } else if (streamOut) { // over the vertices to record, in order (the list holds their numbers)
        ss << "  uint recordN = gl_GlobalInvocationID.x;\n"
              "  if (recordN >= gp.count) return;\n"
              "  uint vtxId = list[recordN], instId = 0u;\n";
        if (copyRole) ss << "  uint ringInN = gp.ringInN;\n";
    } else {
        ss << "  uint vtxId = uint(gl_VertexIndex), instId = uint(gl_InstanceIndex);\n";
        if (copyRole) // a place in the index list that no vertex completed: outside the picture
            ss << "  uint ringInN = gp.ringInN;\n"
                  "  if (vtxId == GEO_NONE) { gl_Position = vec4(8.0, 8.0, 2.0, 1.0); gl_PointSize = 1.0; return; }\n";
    }
    for (size_t i = 0; i < cs.attribs.size(); i++) {
        ss << "  vec4 v_in_" << i << " = ";
        if (i >= nIn) ss << "vec4(0.0);\n";
        // (a vertex number past the converted ones reads the last: the block holds at most 65536)
        else if (readsVertices) ss << (cs.attribs[i].perInstance ? "vinst[instId * " : "vin[min(vtxId, gp.vertices - 1u) * ") << nIn << "u + " << i << "u];\n";
        else ss << "a" << i << ";\n";
    }
    ss << "  vec4 vpos; vec4 vs_out_0";
    for (int i = 1; i < 16; i++) ss << ", vs_out_" << i;
    ss << ";\n";
    if (vtxPointSize) ss << "  float vpsize = 0.0;\n"; // the point size the program exports (export 61, x)
    ss << "  vec4 R[128];\n";
    ss << "  for (int i = 0; i < 128; i++) R[i] = vec4(0.0);\n";
    if (streamOut) ss << "  float SO[32]; for (int i = 0; i < 32; i++) SO[i] = 0.0;\n";
    ss << "  vec4 PV = vec4(0.0); float PS = 0.0;\n";
    if (gsRole) { // where the primitive's vertices lie in the first ring, in dwords, and the primitive's number
        ss << "  R[0] = vec4(uintBitsToFloat(off[0]), uintBitsToFloat(off[1]), uintBitsToFloat(primN), uintBitsToFloat(off[2]));\n";
        ss << "  R[1] = vec4(uintBitsToFloat(off[3]), uintBitsToFloat(off[4]), 0.0, uintBitsToFloat(off[5]));\n";
    } else if (copyRole) { // where the vertex lies in the second ring, in dwords
        ss << "  R[0].x = uintBitsToFloat(vtxId * gp.vertItem);\n";
    } else {
    ss << "  R[0].x = uintBitsToFloat(vtxId);\n";
    ss << "  R[0].y = uintBitsToFloat(instId);\n"; // register 0: vertex number in x, instance number in y
    }
    ss << "  vpos = vec4(0.0, 0.0, 0.0, 1.0);\n";
    for (int i = 0; i < 16; i++) ss << "  vs_out_" << i << " = vec4(0.0);\n";

    // The control-flow program: see "Control flow" above.
    FlowCtx flow;
    flow.scan = ScanCf(bus, vsPhysAddr);
    flow.stage = cfStage;
    flow.cfConst = cfConst;
    FlowDecls(ss, flow.scan);
    for (uint32_t cf = 0; cf <= flow.scan.end; cf++) {
        uint32_t w0 = ReadShaderWord(bus, vsPhysAddr + cf * 8u);
        uint32_t w1 = ReadShaderWord(bus, vsPhysAddr + cf * 8u + 4u);
        ss << "    if (cfPc == " << cf << ") do {\n";
        if ((w1 >> 29) & 1u) {
            AluClauseCtx actx;
            actx.constPrefix = "vs_c";
            actx.aluVec4Count = &cs.aluVec4Count;
            actx.usedConstMask = &cs.usedConstMask;
            actx.bankCount = bankCount;
            actx.isPixelShader = false;
            EmitAluCf(ss, flow, bus, vsPhysAddr, w0, w1, actx);
            ss << "      cfPc = " << (cf + 1) << "; break;\n    } while (false);\n";
        } else {
            uint32_t cfInst = (w1 >> 23) & 0x7Fu;
            bool eop = ((w1 >> 21) & 1u) != 0;
            uint32_t target = w0 & 0x3FFFFFu;
            if (EmitFlowCf(ss, flow, cf, w0, w1)) {
            } else if (cfInst == 0x13u) { // CALL_FS: the fetch shader, done as the load of the vertex's attributes
                for (size_t i = 0; i < cs.attribs.size(); i++) {
                    const auto& a = cs.attribs[i];
                    for (int c = 0; c < 4; c++) {
                        if (a.dstSel[c] == 7u) continue;
                        ss << "      R[" << a.dstGpr << "]." << ChanChar(c) << " = ";
                        if (a.dstSel[c] < 4u) ss << "v_in_" << i << "." << ChanChar(a.dstSel[c]) << ";\n";
                        else if (a.dstSel[c] == 4u) ss << "0.0;\n";
                        else if (a.dstSel[c] == 5u) ss << "1.0;\n";
                        else ss << "0.0;\n";
                    }
                }
            } else if (cfInst == 0x01u || cfInst == 0x02u || cfInst == 0x03u || (cfInst >= 0x1Bu && cfInst <= 0x1Du)) {
                // TEX, VTX, VTX_TC and their _ACK forms: fetches from uniform blocks, and texture instructions
                const uint32_t n = (((w1 >> 10) & 7u) | (((w1 >> 19) & 1u) << 3)) + 1u; // COUNT + COUNT_3
                ss << "      if (activeMask) {\n";
                for (uint32_t i = 0; i < n; i++) {
                    const uint32_t a = vsPhysAddr + (target + i * 2u) * 8u;
                    const uint32_t f0 = ReadShaderWord(bus, a), f1 = ReadShaderWord(bus, a + 4u), f2 = ReadShaderWord(bus, a + 8u);
                    if ((gsRole || copyRole) && EmitRingFetch(ss, f0, f1, f2)) continue;
                    if (!EmitUniformFetch(ss, f0, f1, f2, "vs_c", bankCount, &cs.usedConstMask)) {
                        // A texture sample: the vertex stage has its own 16 texture units and samplers.
                        EmitTexClause(ss, bus, vsPhysAddr, target + i * 2u, 1u, cs.usedTexturesMask, nullptr, true);
                    }
                }
                ss << "      }\n";
            } else if (cfInst >= 0x20u && cfInst <= 0x23u) {
                // MEM_STREAM0..3: write register components into stream-out buffer 0..3. This variant of the
                // program captures the writes to one buffer (streamOut - 1); the draw is run once per buffer. ARRAY_BASE is
                // the dword offset inside the vertex's record, COMP_MASK the components written,
                // ELEM_SIZE + 1 the dwords per element, BURST_COUNT + 1 consecutive registers.
                if (streamOut && cfInst == 0x20u + (streamOut - 1u)) {
                    if (streamOut > 1u) Met("stream-out to a buffer other than 0");
                    const uint32_t base0 = w0 & 0x1FFFu, gpr0 = (w0 >> 15) & 0x7Fu, elem = ((w0 >> 30) & 3u) + 1u;
                    const uint32_t compMask = (w1 >> 12) & 0xFu, burstN = ((w1 >> 17) & 0xFu) + 1u;
                    ss << "      if (activeMask) {\n";
                    for (uint32_t bI = 0; bI < burstN; bI++) {
                        for (uint32_t c = 0; c < 4u; c++) {
                            const uint32_t dw = base0 + bI * elem + c;
                            if (!(compMask & (1u << c)) || dw >= 32u) continue;
                            ss << "        SO[" << dw << "] = " << ExportReg(w0, gpr0 + bI) << "." << ChanChar(c) << ";\n";
                            cs.soDwordMask |= 1u << dw;
                        }
                    }
                    ss << "      }\n";
                }
            } else if (cfInst == 0x27u || cfInst == 0x28u) {
                const uint32_t arrayBase0 = w0 & 0x1FFFu;
                uint32_t expType   = (w0 >> 13) & 3u;
                const uint32_t rwGpr0 = (w0 >> 15) & 0x7Fu;
                const uint32_t burst = ((w1 >> 17) & 0xFu) + 1u; // BURST_COUNT: consecutive exports / GPRs
                for (uint32_t bI = 0; bI < burst; bI++) {
                uint32_t arrayBase = arrayBase0 + bI;
                uint32_t rwGpr = rwGpr0 + bI;
                uint8_t sel[4] = {
                    uint8_t(w1 & 7u), uint8_t((w1 >> 3) & 7u),
                    uint8_t((w1 >> 6) & 7u), uint8_t((w1 >> 9) & 7u)
                };
                std::string val = SwizzleVec4(ExportReg(w0, rwGpr), sel);
                if (expType == 1u && arrayBase == 60u) {
                    ss << "      if (activeMask) {\n";
                    ss << "        vpos = " << val << ";\n";
                    if (screenDims) {
                        // Viewport transform disabled (PA_CL_VTE_CNTL): positions are already window coordinates.
                        ss << "        vpos = vec4(vpos.x / " << ((screenDims >> 16) * 0.5f) << " - 1.0, 1.0 - vpos.y / "
                           << ((screenDims & 0xFFFFu) * 0.5f) << ", clamp(vpos.z, 0.0, 1.0), 1.0);\n";
                    } else {
                    // The host's clip space has y up like the guest's (the renderer's viewport has a negative
                    // height); only depth needs remapping from -w..w to 0..w.
                    ss << "        vpos.z = vpos.z * 0.5 + vpos.w * 0.5;\n";
                    }
                    ss << "      }\n";
                } else if (expType == 1u && arrayBase == 61u && vtxPointSize) {
                    // The misc vector: the point size in x (the whole width, in pixels, as Mesa's r600 driver
                    // exports gl_PointSize there).
                    ss << "      if (activeMask) vpsize = " << val << ".x;\n";
                } else if (expType == 2u && arrayBase < 40u) {
                    // Param export p carries semantic SPI_VS_OUT_ID[p]; the PS looks inputs up by semantic,
                    // so the varying location is the semantic ID.
                    uint32_t loc = arrayBase;
                    if (vsOutId) loc = (vsOutId[arrayBase / 4u] >> ((arrayBase % 4u) * 8u)) & 0xFFu;
                    if (loc < 16u) ss << "      if (activeMask) vs_out_" << loc << " = " << val << ";\n";
                }
                }
            } else if (cfInst == 0x26u && (esRole || gsRole)) {
                EmitRingWrite(ss, w0, w1);
            } else if (gsRole && cfInst >= 0x15u && cfInst <= 0x17u) { // EMIT_VERTEX, EMIT_CUT_VERTEX, CUT_VERTEX
                ss << "      if (activeMask) { " << (cfInst != 0x17u ? kGeoEmit : "") << (cfInst != 0x15u ? "run = 0u; " : "") << "}\n";
            } else if ((cfInst >= 0x15u && cfInst <= 0x17u) || cfInst == 0x26u) {
                NotModelled("geometry-stage instruction (EMIT_VERTEX / CUT_VERTEX / MEM_RING) in a program of another stage");
            } else {
                char nm[64]; std::snprintf(nm, sizeof(nm), "control-flow instruction 0x%02x in a vertex program (skipped)", cfInst);
                NotModelled(nm);
            }
            if (eop) ss << "      cfPc = -1; break;\n    } while (false);\n";
            else ss << "      cfPc = " << (cf + 1) << "; break;\n    } while (false);\n";
        }
    }
    if (flow.scan.loops || flow.scan.calls) ss << "    if (cfPc > " << flow.scan.end << ") cfPc = -1;\n  }\n";
    if (gsRole) {
        ss << "  for (uint i = (primO * gp.maxVerts + emitN) * gp.perOut; i < (primO + 1u) * gp.maxVerts * gp.perOut; i++) idxOut[i] = GEO_NONE;\n";
    } else if (esRole) {
    } else if (streamOut) {
        // Store MEM_STREAM exports directly. No rasterization or interpolation:
        // integer payloads and NaN bit patterns must survive the round trip.
        for (uint32_t i = 0; i < 32; ++i)
            if (cs.soDwordMask & (1u << i))
                ss << "  records[recordN * 32u + " << i << "u] = floatBitsToUint(SO[" << i << "]);\n";
    } else {
    ss << "  gl_Position = vpos;\n";
    // Window y = offset + scale * y. The host's viewport is the negative-scale case (y up in clip space is up
    // on the surface); a positive scale puts the image the other way up, done here.
    if (flipY) ss << "  gl_Position.y = -gl_Position.y;\n";
    {
        // The chip's point is a square of twice PA_SU_POINT_SIZE's width (12.4 fixed point). ASSUMPTION: the
        // height (15:0) is taken to be the width; the host's points are square. With USE_VTX_POINT_SIZE the
        // vertex program's size, clamped to PA_SU_POINT_MINMAX (half sizes in 12.4: min in 15:0, max in 31:16;
        // ASSUMPTION: the clamp applies to that size only, as Mesa's r600 driver programs it).
        const float size = pointSize ? std::max(1.0f, float(pointSize >> 16) / 8.0f) : 1.0f;
        char buf[128];
        if (vtxPointSize)
            std::snprintf(buf, sizeof buf, "  gl_PointSize = max(min(max(vpsize, %.4f), %.4f), 1.0);\n", double(vtxPointSize & 0xFFFFu) / 8.0,
                          double((vtxPointSize >> 16) & 0xFFFFu) / 8.0);
        else std::snprintf(buf, sizeof buf, "  gl_PointSize = %.4f;\n", double(size));
        ss << buf;
    }
    for (int i = 0; i < 16; i++) ss << "  o" << i << " = vs_out_" << i << ";\n";
    }
    ss << "}\n";
    cs.source = ss.str();
    ScalarizeRegisters(cs.source);
    MakePrecise(cs.source);
    FinalizeUniformDecl(cs.source, bankCount, cs, "vs_c");
    FinalizeResources(cs.source, cs, true);
    cs.valid = true; // compiled to SPIR-V by the renderer on first use
    if (vsCache_.size() < 2) {
        std::printf("[R700-VS 0x%08x fs=0x%08x attribs=%zu valid=%d]\n",
                    vsPhysAddr, fsPhysAddr, cs.attribs.size(), int(cs.valid));
    }
    if (flow.cfUse) { cfUse_[baseKey] = flow.cfUse; key = MixCfConsts(baseKey, flow.cfUse, cfConst, cfStage); }
    auto [insIt, _] = vsCache_.emplace(key, std::move(cs));
    return insIt->second.valid ? &insIt->second : nullptr;
}

const CompiledShader* R700ShaderCompiler::GetPixelShader(const console::Bus& bus, uint32_t psPhysAddr,
                                                         const uint32_t* psInputCntl, uint32_t numPsInputs,
                                                         const uint16_t* texDepth, uint32_t colorExport, uint32_t alphaTest,
                                                         uint32_t intOut, uint32_t posReg, const uint32_t* cfConst, uint32_t outMode) {
    if (psPhysAddr == 0) return nullptr;
    uint32_t hdr[64];
    for (uint32_t i = 0; i < 64; i++) hdr[i] = ReadShaderWord(bus, psPhysAddr + i * 4u);
    uint64_t key = HashWords(hdr, 64, psPhysAddr);
    if (colorExport) key = HashWords(&colorExport, 1, key);
    if (alphaTest) key = HashWords(&alphaTest, 1, key ^ 0x414Cu);
    if (intOut) key = HashWords(&intOut, 1, key ^ 0x494Eu);
    if (psInputCntl && numPsInputs > 0) {
        key = HashWords(psInputCntl, std::min<uint32_t>(numPsInputs, 16u), key);
    }
    if (texDepth) { // 3D-texture slots change the generated sampling code
        uint32_t d[16];
        for (uint32_t i = 0; i < 16u; i++) d[i] = texDepth[i];
        key = HashWords(d, 16, key);
    }
    if (posReg) key = HashWords(&posReg, 1, key ^ 0x504F53ull);
    if (outMode) key = HashWords(&outMode, 1, key ^ 0x4F4Dull);
    const bool dual = (outMode & 0x200u) != 0u;
    const bool probe = (probeAddr_ != 0 && (probeAddr_ == psPhysAddr || probeAddr_ == 0xFFFFFFFFu) && !probeExpr_.empty()); // ffffffff: every shader
    if (probe) key = HashWords(&probeVersion_, 1, key ^ 0x50524FULL);
    // A program with loops or conditions on boolean constants is translated for the values those registers hold.
    const uint64_t baseKey = key;
    if (auto u = cfUse_.find(baseKey); u != cfUse_.end()) key = MixCfConsts(key, u->second, cfConst, 0u);
    auto it = psCache_.find(key);
    if (it != psCache_.end()) return it->second.valid ? &it->second : nullptr;

    CompiledShader cs;
    uint32_t bankCount[16] = {};
    cs.stage = ShaderStage::Pixel;
    bool depthExport = false; // the program exports its own depth (61)

    std::ostringstream ss;
    ss << kGlslPrelude;
    // A probe expression that starts with '!' also turns the shader's own pixel kills off (debugging aid).
    const bool probeNoKill = probe && probeExpr_[0] == '!';
    const std::string probeExpr = probe ? probeExpr_.substr(probeNoKill ? 1 : 0) : std::string();
    ss << "layout(std430, set = 0, binding = " << kBindPsScale << ") readonly buffer TexScale { vec4 s[16]; vec4 x; vec4 c[4]; } ts;\n"
          "#define TSUV(i, uv) min((uv) * ts.s[i].xy, ts.s[i].zw)\n";
    ss << "layout(std430, set = 0, binding = " << kBindPsConsts << ") readonly buffer PsConsts {\n";
    ss << "  vec4 C[256];\n";
    ss << "@UDECL@\n";
    ss << "@TEX@";
    for (int i = 0; i < 16; i++) ss << "layout(location = " << i << ") in vec4 i" << i << ";\n";
    // An unsigned-integer colour target takes the export register's bits as they are (the guest's shader
    // builds them with integer instructions): GPU texture compression renders whole BC blocks this way.
    // A blend factor of the second colour output: both go to the blender (dual-source blending).
    if (outMode & 0x100u) ss << "layout(set = 0, binding = " << kBindRop << ") uniform texture2D ropDestination;\n";
    if (intOut) ss << "layout(location = 0) out uvec4 fragOut;\n";
    else if (dual) ss << "layout(location = 0, index = 0) out vec4 fragOut;\nlayout(location = 0, index = 1) out vec4 fragOut1;\n";
    else ss << "layout(location = 0) out vec4 fragOut;\n";
    ss << "void main() {\n";
    if (outMode & 0x400u) {
        ss << "  uvec2 parity = uvec2(gl_FragCoord.xy) & uvec2(1u);\n"
              "  uint maskRow = parity.y == 0u ? uint(ts.x.y) : uint(ts.x.z);\n"
              "  gl_SampleMask[0] = int((maskRow >> (8u * parity.x)) & 255u);\n";
    }
    for (int i = 0; i < 16; i++) ss << "  vec4 ps_in_" << i << " = i" << i << ";\n";
    ss << "  vec4 fragColor0;\n";
    if (dual) ss << "  vec4 fragColor1 = vec4(0.0);\n";
    ss << "  vec4 R[128];\n";
    ss << "  for (int i = 0; i < 128; i++) R[i] = vec4(0.0);\n";
    ss << "  vec4 PV = vec4(0.0); float PS = 0.0;\n";
    ss << "  fragColor0 = vec4(0.0, 0.0, 0.0, 1.0);\n";
    // Map PS inputs into R[0..N-1] via SPI_PS_INPUT_CNTL_i (or identity if none provided)
    uint32_t nIn = (numPsInputs > 0 && numPsInputs <= 16u) ? numPsInputs : 16u;
    for (uint32_t i = 0; i < nIn; i++) {
        uint32_t sem = (psInputCntl && i < numPsInputs) ? (psInputCntl[i] & 0xFFu) : i;
        if (sem < 16u) {
            ss << "  R[" << i << "] = ps_in_" << sem << ";\n";
        }
    }

    // SPI_PS_IN_CONTROL_0 POSITION_ENA: one input register receives the pixel's window position instead of an
    // interpolated value: x, y in pixels (centres at .5), depth, and w (the host hands over 1/w).
    if (posReg) ss << "  R[" << (posReg & 0x1Fu) << "] = vec4(gl_FragCoord.x, gl_FragCoord.y, gl_FragCoord.z, 1.0 / gl_FragCoord.w);\n";
    // Control flow only ever jumps forward, so each CF instruction is a guarded straight-line block
    // (an interpreter loop here costs the host GPU an order of magnitude in shader time).
    if (probe) cs.aluVec4Count = 256u; // arbitrary debug expressions can read any register
    if (probe) ss << "  vec4 dbgv = vec4(0.0);\n";
    FlowCtx flow;
    flow.scan = ScanCf(bus, psPhysAddr);
    flow.pixel = true;
    flow.stage = 0u;
    flow.cfConst = cfConst;
    FlowDecls(ss, flow.scan);
    for (uint32_t cf = 0; cf <= flow.scan.end; cf++) {
        uint32_t w0 = ReadShaderWord(bus, psPhysAddr + cf * 8u);
        uint32_t w1 = ReadShaderWord(bus, psPhysAddr + cf * 8u + 4u);
        ss << "    if (cfPc == " << cf << ") do {\n";
        if (probe && probeCf_ == int(cf)) ss << "      dbgv = " << probeExpr << ";\n";
        if ((w1 >> 29) & 1u) {
            AluClauseCtx actx;
            actx.constPrefix = "ps_c";
            actx.aluVec4Count = &cs.aluVec4Count;
            actx.usedConstMask = &cs.usedConstMask;
            actx.bankCount = bankCount;
            actx.isPixelShader = true;
            EmitAluCf(ss, flow, bus, psPhysAddr, w0, w1, actx);
            ss << "      cfPc = " << (cf + 1) << "; break;\n    } while (false);\n";
        } else {
            uint32_t cfInst = (w1 >> 23) & 0x7Fu;
            bool eop = ((w1 >> 21) & 1u) != 0;
            uint32_t target = w0 & 0x3FFFFFu;
            if (EmitFlowCf(ss, flow, cf, w0, w1)) {
            } else if (cfInst == 0x01u || cfInst == 0x02u || cfInst == 0x03u || (cfInst >= 0x1Bu && cfInst <= 0x1Du)) {
                // TEX, VTX, VTX_TC and their _ACK forms: texture instructions, and fetches from uniform blocks
                const uint32_t n = (((w1 >> 10) & 0x7u) | (((w1 >> 19) & 1u) << 3)) + 1u; // COUNT + COUNT_3
                ss << "      if (activeMask) {\n";
                for (uint32_t i = 0; i < n; i++) {
                    const uint32_t a = psPhysAddr + (target + i * 2u) * 8u;
                    const uint32_t f0 = ReadShaderWord(bus, a), f1 = ReadShaderWord(bus, a + 4u), f2 = ReadShaderWord(bus, a + 8u);
                    if (EmitUniformFetch(ss, f0, f1, f2, "ps_c", bankCount, &cs.usedConstMask)) Met("uniform-block fetch in a pixel program");
                    else EmitTexClause(ss, bus, psPhysAddr, target + i * 2u, 1u, cs.usedTexturesMask, texDepth);
                }
                ss << "      }\n";
            } else if (cfInst == 0x27u || cfInst == 0x28u) {
                uint32_t arrayBase = w0 & 0x1FFFu;
                uint32_t expType   = (w0 >> 13) & 3u;
                uint32_t rwGpr     = (w0 >> 15) & 0x7Fu;
                uint8_t sel[4] = {
                    uint8_t(w1 & 7u), uint8_t((w1 >> 3) & 7u),
                    uint8_t((w1 >> 6) & 7u), uint8_t((w1 >> 9) & 7u)
                };
                // Pixel exports 0..7 are color targets; this variant renders the one selected by colorExport.
                const uint32_t burst = ((w1 >> 17) & 0xFu) + 1u;
                for (uint32_t bI = 0; bI < burst; bI++) {
                    if (expType == 0u && arrayBase + bI == 61u) {
                        // The pixel program's own depth (export 61, in x). ASSUMPTION: used whenever the program
                        // exports it (DB_SHADER_CONTROL.Z_EXPORT_ENABLE is taken to be set with it, as the console's
                        // driver sets it from the program's header); the stencil and mask exports in y and z are not done.
                        Met("pixel program's own depth (export 61)");
                        ss << "      if (activeMask) gl_FragDepth = " << SwizzleVec4(ExportReg(w0, rwGpr + bI), sel) << ".x;\n";
                        depthExport = true;
                    }
                    if (expType != 0u || arrayBase + bI >= 8u) continue;
                    cs.colorExportMask |= 1u << (arrayBase + bI);
                    if (dual && arrayBase + bI == 1u) ss << "      if (activeMask) fragColor1 = " << SwizzleVec4(ExportReg(w0, rwGpr + bI), sel) << ";\n";
                    if (arrayBase + bI == colorExport) {
                        ss << "      if (activeMask) fragColor0 = " << SwizzleVec4(ExportReg(w0, rwGpr + bI), sel) << ";\n";
                    }
                }
            }
            else if (cfInst != 0x13u) { // (CALL_FS has no meaning in a pixel program)
                char nm[64]; std::snprintf(nm, sizeof(nm), "control-flow instruction 0x%02x in a pixel program (skipped)", cfInst);
                NotModelled(nm);
            }
            if (eop) ss << "      cfPc = -1; break;\n    } while (false);\n";
            else ss << "      cfPc = " << (cf + 1) << "; break;\n    } while (false);\n";
        }
    }
    if (flow.scan.loops || flow.scan.calls) ss << "    if (cfPc > " << flow.scan.end << ") cfPc = -1;\n  }\n";
    if (alphaTest) {
        // Alpha test (SX_ALPHA_TEST_CONTROL): the fragment is dropped when the comparison of its alpha
        // against the reference value fails. ts.x.x carries SX_ALPHA_REF.
        static const char* const kFail[8] = { "true", "!(fragColor0.w < ts.x.x)", "!(fragColor0.w == ts.x.x)", "!(fragColor0.w <= ts.x.x)",
                                              "!(fragColor0.w > ts.x.x)", "!(fragColor0.w != ts.x.x)", "!(fragColor0.w >= ts.x.x)", "false" };
        ss << "  if (" << kFail[alphaTest & 7u] << ") discard;\n";
    }
    if (probe) {
        if (probeCf_ < 0) ss << "  dbgv = " << probeExpr << ";\n";
        ss << "  fragColor0 = dbgv;\n";
    }
    if (intOut == 16u) ss << "  fragOut = floatBitsToUint(fragColor0) & uvec4(0xFFFFu);\n}\n";
    else if (intOut) ss << "  fragOut = floatBitsToUint(fragColor0);\n}\n";
    else if (outMode & 0x100u) {
        // Each bit of the low nibble selects one (source, destination) combination.
        ss << "  uint src = packUnorm4x8(fragColor0);\n"
              "  uint dst = packUnorm4x8(texelFetch(sampler2D(ropDestination, S_15), ivec2(gl_FragCoord.xy), 0));\n"
              "  uint result = 0u;\n";
        for (unsigned i = 0; i < 4; ++i)
            if (outMode & (1u << i)) ss << "  result |= " << (i & 2 ? "src" : "~src") << " & " << (i & 1 ? "dst" : "~dst") << ";\n";
        ss << "  fragOut = unpackUnorm4x8(result);\n}\n";
    }
    else if (dual) ss << "  fragOut = fragColor0; fragOut1 = fragColor1;\n}\n";
    else ss << "  fragOut = fragColor0;\n}\n";
    cs.source = ss.str();
    if (depthExport) { // the depth of a pixel whose export the program skips: the interpolated one
        const std::string at = "  fragColor0 = vec4(0.0, 0.0, 0.0, 1.0);\n";
        cs.source.insert(cs.source.find(at) + at.size(), "  gl_FragDepth = gl_FragCoord.z;\n");
    }
    if (probeNoKill) // debugging aid: the program's own pixel kills are left out
        for (size_t at = 0; (at = cs.source.find(" discard;", at)) != std::string::npos;) cs.source.replace(at, 9, " {}");
    ScalarizeRegisters(cs.source);
    FinalizeUniformDecl(cs.source, bankCount, cs, "ps_c");
    FinalizeResources(cs.source, cs, false);
    cs.valid = true; // compiled to SPIR-V by the renderer on first use
    if (psCache_.size() < 2) {
        std::printf("[R700-PS 0x%08x texMask=0x%x valid=%d]\n",
                    psPhysAddr, cs.usedTexturesMask, int(cs.valid));
    }
    if (flow.cfUse) { cfUse_[baseKey] = flow.cfUse; key = MixCfConsts(baseKey, flow.cfUse, cfConst, 0u); }
    auto [insIt, _] = psCache_.emplace(key, std::move(cs));
    return insIt->second.valid ? &insIt->second : nullptr;
}

} // namespace host
