#include "debug/debug.h"
#include "host/metal/renderer_impl.h"

namespace host {

// VGT_PRIMITIVE_TYPE. Metal has points, line lists and strips, triangle lists and strips; the chip's other
// types are turned into those through the index buffer (see "Index buffer" in ExecuteDraw):
//   5 fan, 21 polygon           -> triangle list (v0, vi, vi+1)
//   19 quad list                -> triangle list (two per quad)
//   20 quad strip               -> triangle strip (the same triangles, vertex for vertex)
//   18 line loop                -> line strip with the first vertex repeated at the end
//   17 rectangle list           -> triangle list, the fourth corner made up from the three given
//   10-13 lists and strips with adjacency -> the same without the adjacent vertices (which only a
//                                  geometry shader reads)
//   16 triangles with edge flags -> triangle list (the flags only matter for outlines)
// NOT DONE: 22-28 (the chip's 2D copy / fill / line types). They and the unused numbers are not drawn.
// What is lost in the conversions: which vertex a flat-shaded primitive takes its values from.
static bool KnownPrimitive(uint32_t primType) {
    return (primType >= 1u && primType <= 6u) || (primType >= 10u && primType <= 13u) || (primType >= 16u && primType <= 21u);
}
static MTLPrimitiveType MapPrimitive(uint32_t primType) {
    switch (primType) {
    case 1: return MTLPrimitiveTypePoint;
    case 2: case 10: return MTLPrimitiveTypeLine;
    case 3: case 11: case 18: return MTLPrimitiveTypeLineStrip;
    case 6: case 13: case 20: return MTLPrimitiveTypeTriangleStrip;
    default: return MTLPrimitiveTypeTriangle;
    }
}
static bool TrianglePrimitive(uint32_t primType) {
    return primType == 4u || primType == 5u || primType == 6u || primType == 12u || primType == 13u || primType == 16u ||
           primType == 19u || primType == 20u || primType == 21u;
}

// The primitives a geometry program is run for: vertex numbers, `per` to a primitive, in `out`; `at(i)` is the
// guest's index i. The order inside a primitive decides which way round it faces: for every second triangle of a
// strip the first two are exchanged, as for a strip drawn plainly (the order the chip hands them over in is
// not known: ASSUMPTION, as are the two triangles of a quad and a rectangle as one primitive of three).
static uint32_t GeometryInput(uint32_t primType) {
    switch (primType) {
    case 1: return 1;
    case 2: case 3: case 18: return 2;
    case 10: case 11: return 4;
    case 12: case 13: return 6;
    default: return 3;
    }
}
template <class At, class Cut>
static uint32_t AssemblePrimitives(uint32_t primType, uint32_t n, At at, Cut cut, uint32_t* out, uint32_t room) {
    uint32_t* p = out;
    const uint32_t per = GeometryInput(primType);
    auto put = [&](std::initializer_list<uint32_t> v) { if (uint32_t(p - out) + per <= room) for (uint32_t i : v) *p++ = at(i); };
    // Runs between restart indices (a list is one run: the restart index only cuts strips, fans and loops).
    const bool runs = primType == 3u || primType == 5u || primType == 6u || primType == 11u || primType == 13u || primType == 18u || primType == 20u || primType == 21u;
    for (uint32_t b = 0; b < n;) {
        uint32_t e = runs ? b : n;
        while (runs && e < n && !cut(e)) e++;
        const uint32_t c = e - b;
        switch (primType) {
        case 1:  for (uint32_t i = b; i < e; i++) put({i}); break;
        case 2:  for (uint32_t i = b; i + 2u <= e; i += 2u) put({i, i + 1u}); break;
        case 3: case 18:
            for (uint32_t i = b; i + 1u < e; i++) put({i, i + 1u});
            if (primType == 18u && c > 2u) put({e - 1u, b});
            break;
        case 5: case 21: for (uint32_t i = b + 1u; i + 1u < e; i++) put({b, i, i + 1u}); break;
        case 6: case 20: for (uint32_t i = 0; i + 2u < c; i++) { if (i & 1u) put({b + i + 1u, b + i, b + i + 2u}); else put({b + i, b + i + 1u, b + i + 2u}); } break;
        case 10: for (uint32_t i = b; i + 4u <= e; i += 4u) put({i, i + 1u, i + 2u, i + 3u}); break;
        case 11: for (uint32_t i = b; i + 3u < e; i++) put({i, i + 1u, i + 2u, i + 3u}); break;
        case 12: for (uint32_t i = b; i + 6u <= e; i += 6u) put({i, i + 1u, i + 2u, i + 3u, i + 4u, i + 5u}); break;
        case 13: { // triangle i has corners 2i, 2i+2, 2i+4; beside it lie its neighbours in the strip and the odd vertices
            const uint32_t t = c >= 6u ? (c - 4u) / 2u : 0u;
            for (uint32_t i = 0; i < t; i++) {
                const uint32_t v = b + 2u * i;
                const uint32_t before = i == 0u ? v + 1u : v - 2u, after = i + 1u == t ? v + 5u : v + 6u;
                if (i & 1u) put({v + 2u, before, v, v + 3u, v + 4u, after});
                else        put({v, before, v + 2u, after, v + 4u, v + 3u});
            }
            break;
        }
        case 19: for (uint32_t i = b; i + 4u <= e; i += 4u) { put({i, i + 1u, i + 2u}); put({i, i + 2u, i + 3u}); } break;
        default: for (uint32_t i = b; i + 3u <= e; i += 3u) put({i, i + 1u, i + 2u}); break; // 4, 16, 17
        }
        b = e + 1u;
    }
    return uint32_t(p - out) / per;
}

void MetalRenderer::Impl::EvictOldestMesh() {
    auto it = meshCache.find(meshOrder.front());
    meshBytes -= it->second.bytes;
    meshCache.erase(it);
    meshOrder.pop_front();
}

bool MetalRenderer::Impl::ExecuteDraw(console::Bus& bus, const R700DrawState& s) {
    if (!s.regs || s.vtxCount == 0 || s.vsAddr == 0) return false;
    // Depth-only draw: colour writes are off (CB_COLOR_CONTROL SPECIAL_OP 1, or an empty target mask) and
    // a depth surface is bound and in use. Its size comes from DB_DEPTH_SIZE (pitch in 8-pixel tiles,
    // pitch * height in 64-pixel tiles).
    uint32_t depthOnlyW = 0, depthOnlyH = 0;
    if (!s.streamOut && (s.dbDepthCtrl & 0x7u) && s.psColorExport == 0u && RegGet(*s.regs, 0x2800Cu) != 0u &&
        (((s.cbColorCtrl >> 4) & 7u) == 1u || (s.regs->count(0x28238u) && (RegGet(*s.regs, 0x28238u) & 0xFu) == 0u))) {
        const uint32_t dsz = RegGet(*s.regs, 0x28000u);
        const uint32_t dp = ((dsz & 0x3FFu) + 1u) * 8u;
        const uint32_t dh = uint32_t((uint64_t((dsz >> 10) & 0xFFFFFu) + 1u) * 64u / dp);
        if (dp <= kMaxSurface && dh > 0u && dh <= kMaxSurface && (s.cb0Base == 0u || dp != s.cb0Width || dh < s.cb0Height || dh > s.cb0Height + 16u)) {
            depthOnlyW = dp; depthOnlyH = dh;
        }
    }
    if (!s.streamOut) { // stream-out uses neither a colour target nor a pixel shader
        if (!depthOnlyW) {
            if (s.cb0Base == 0 || s.cb0Width == 0 || s.cb0Height == 0) return false;
            if (s.cb0Width > kMaxSurface || s.cb0Height > kMaxSurface) return false;
        }
        if (s.psAddr == 0) return false;
    }
    uint64_t& drawsExecuted = o.drawsExecuted_;

    uint32_t vtxSemantic[32];
    for (uint32_t n = 0; n < 32u; n++) vtxSemantic[n] = RegGet(*s.regs, 0x28380u + n * 4u);
    bool semValid = false;
    for (uint32_t n = 0; n < 32u; n++) semValid |= (vtxSemantic[n] != 0u);
    uint32_t vsOutId[10];
    bool outIdValid = false;
    for (uint32_t n = 0; n < 10u; n++) {
        vsOutId[n] = RegGet(*s.regs, 0x28614u + n * 4u); // SPI_VS_OUT_ID_0..9
        outIdValid |= (vsOutId[n] != 0u);
    }
    // PA_CL_VTE_CNTL with no viewport scale/offset enabled: the shader emits window coordinates directly.
    static const bool s_screenSpaceEn = debug::Value("gpu.screenspace") != nullptr;
    const bool screenSpace = s_screenSpaceEn && s.regs->count(0x28818u) != 0 && (RegGet(*s.regs, 0x28818u) & 0x3Fu) == 0u && s.cb0Width && s.cb0Height;
    static const bool s_tm = debug::Value("gpu.stats") != nullptr;
    static uint64_t s_tmAcc[8] = {}, s_tmN = 0;
    uint64_t tmPrev = s_tm ? mach_absolute_time() : 0;
    auto tmMark = [&](int k) { if (s_tm) { uint64_t now = mach_absolute_time(); s_tmAcc[k] += now - tmPrev; tmPrev = now; } };
    // The chip joins a vertex output to a pixel input when their 8-bit semantic numbers are equal
    // (SPI_VS_OUT_ID_n against SPI_PS_INPUT_CNTL_n), and titles pick any numbers they like. The host
    // has 16 varying slots, so the join is done here: output p goes to the slot of the pixel input
    // that asks for its semantic, and the pixel shader reads slot i for input i.
    uint32_t linkOutId[10];
    uint32_t linkPsCntl[32];
    const uint32_t* vsOutIdArg = outIdValid ? vsOutId : nullptr;
    const uint32_t* psCntlArg = s.psInputCntl;
    // SPI_PS_IN_CONTROL_0: POSITION_ENA (bit 8), POSITION_ADDR (bits 10-14)
    const uint32_t psInCtl0 = RegGet(*s.regs, 0x286CCu);
    const uint32_t posSlot = (psInCtl0 & 0x100u) ? ((psInCtl0 >> 10) & 0x1Fu) : 0xFFu;
    if (outIdValid && s.numPsInputs > 0u && s.numPsInputs <= 16u) {
        for (uint32_t n = 0; n < 10u; n++) {
            uint32_t w = 0;
            for (uint32_t b = 0; b < 4u; b++) {
                const uint32_t sem = (vsOutId[n] >> (b * 8u)) & 0xFFu;
                uint32_t slot = 0xFFu;
                for (uint32_t i = 0; i < s.numPsInputs; i++) {
                    if (i == posSlot) continue; // that input register takes the window position, not a vertex output
                    if ((s.psInputCntl[i] & 0xFFu) == sem) { slot = i; break; }
                }
                w |= slot << (b * 8u);
            }
            linkOutId[n] = w;
        }
        for (uint32_t i = 0; i < s.numPsInputs; i++) linkPsCntl[i] = (s.psInputCntl[i] & ~0xFFu) | i;
        vsOutIdArg = linkOutId;
        psCntlArg = linkPsCntl;
    }
    const bool geo = s.gsAddr != 0u;
    const CompiledShader* vs = o.shaderCompiler_.GetVertexShader(bus, s.vsAddr, geo ? 0u : s.fsAddr, semValid ? vtxSemantic : nullptr, vsOutIdArg,
                                                                 screenSpace ? ((s.cb0Width << 16) | s.cb0Height) : 0u,
                                                                 s.streamOut ? 1u + s.streamOut->buffer : 0u,
                                                                 !s.streamOut && !screenSpace && BitsToF32(RegGet(*s.regs, 0x28444u)) > 0.0f,
                                                                 s.regs->flat(0x3E200u), // SQ_LOOP_CONST_0.., SQ_BOOL_CONST_0..
                                                                 geo ? GeometryRole::Copy : GeometryRole::None);
    // The program that reads the title's vertices, its constants and its textures: with a geometry stage not the
    // one the host draws with (see shader.h).
    const CompiledShader* in = !geo ? vs : o.shaderCompiler_.GetVertexShader(bus, s.esAddr, s.fsAddr, semValid ? vtxSemantic : nullptr, nullptr, 0, 0, false,
                                                                            s.regs->flat(0x3E200u), GeometryRole::VertexToRing);
    const CompiledShader* gs = !geo ? nullptr : o.shaderCompiler_.GetVertexShader(bus, s.gsAddr, 0, nullptr, nullptr, 0, 0, false,
                                                                                 s.regs->flat(0x3E200u), GeometryRole::Geometry);
    const bool so = (s.streamOut != nullptr);
    {
        static std::unordered_set<uint64_t> s_seen;
        uint64_t k = (uint64_t(s.vsAddr) << 32) | s.psAddr;
        if (s_seen.size() < 40 && s_seen.insert(k).second) {
            std::printf("[MTL3D-LINK] vs=%08x ps=%08x outId=%08x %08x %08x numPsIn=%u psIn=", s.vsAddr, s.psAddr, vsOutId[0], vsOutId[1], vsOutId[2], s.numPsInputs);
            for (uint32_t i = 0; i < std::min<uint32_t>(s.numPsInputs, 10u); i++) std::printf("%x ", s.psInputCntl[i]);
            std::printf("\n");
        }
    }
    uint16_t texDepth[16];
    for (uint32_t slot = 0; slot < 16u; slot++) texDepth[slot] = uint16_t(TexDepth3D(*s.regs, slot));
    const uint32_t alphaCtl = RegGet(*s.regs, 0x28410u); // SX_ALPHA_TEST_CONTROL
    soNoPs.stage = ShaderStage::Pixel; soNoPs.valid = true;
    // What the pixel shader itself has to do for the blender (CB_COLOR_CONTROL and the blend word, below):
    //  - ROP3 other than 0xCC (copy): the logic operation of source and destination, on 8-bit targets that are not
    //    sRGB. NOT DONE on others. ASSUMPTION: blending is then off.
    //  - a blend factor of the second colour output: that output, on target 0 only.
    const uint32_t outTarget = s.psColorExport & 7u, ropCode = (s.cbColorCtrl >> 16) & 0xFFu;
    uint32_t outMode = 0;
    if (!so && !depthOnlyW) {
        const uint32_t info = RegGet(*s.regs, 0x280A0u + outTarget * 4u);
        const bool ropTarget = CbFormatToKind(s.cb0Format) == 0u && ((info >> 12) & 7u) != 6u && ((ropCode >> 4) == (ropCode & 0xFu));
        const uint32_t word = RegGet(*s.regs, 0x28780u + ((s.cbColorCtrl & 0x80u) ? outTarget * 4u : 0u));
        auto second = [](uint32_t f) { f &= 0x1Fu; return f >= 15u && f <= 18u; };
        if (ropCode != 0xCCu && ropTarget) outMode = 0x100u | ropCode;
        else if (outTarget == 0u && ((s.cbColorCtrl >> 8) & 1u) && !IntegerTarget(CbFormatToKind(s.cb0Format)) &&
                 (second(word) || second(word >> 8) || ((word >> 29 & 1u) && (second(word >> 16) || second(word >> 24))))) outMode = 0x200u;
    }
    const CompiledShader* ps = so ? &soNoPs : o.shaderCompiler_.GetPixelShader(bus, s.psAddr, psCntlArg, s.numPsInputs, texDepth, s.psColorExport,
                                                                // enabled (bit 3) and not bypassed (bit 8); "always" needs no test
                                                                ((alphaCtl & 0x108u) == 0x8u && (alphaCtl & 7u) != 7u) ? (8u | (alphaCtl & 7u)) : 0u,
                                                                // The depth-only scratch attachment is always RGBA8.
                                                                depthOnlyW ? 0u : s.cb0Format == 34u ? 32u : s.cb0Format == 31u ? 16u : 0u,
                                                                // SPI_PS_IN_CONTROL_0: POSITION_ENA (bit 8), POSITION_ADDR (bits 10-14)
                                                                (RegGet(*s.regs, 0x286CCu) & 0x100u) ? (0x100u | ((RegGet(*s.regs, 0x286CCu) >> 10) & 0x1Fu)) : 0u,
                                                                s.regs->flat(0x3E200u), outMode);
    if (!vs || !ps || !in || (geo && !gs)) {
        static uint32_t s_noShader = 0;
        if (s_noShader++ < 12) std::printf("[MTL3D] no shader: vs=%08x(%s) ps=%08x(%s) cb0=%08x fmt=%u\n", s.vsAddr, vs ? "ok" : "FAIL",
                                           s.psAddr, ps ? "ok" : "FAIL", s.cb0Base, s.cb0Format);
        return false;
    }
    {
        static const bool s_sigInstalled = [](){ std::signal(SIGUSR2, OnDumpSignal); return true; }();
        (void)s_sigInstalled;
        if (__builtin_expect(g_dumpSignal, 0)) {
            g_dumpSignal = 0;
            // Optional shader probe for this dump: "<pixel shader address, hex> <block or -1> <expression>".
            // Optional experiment: <debug folder>/dbg_zequal.txt holds a compare function (0-7) to use in place of EQUAL.
            g_dbgZEqual = 2u;
            g_dbgFlags = g_dbgFlagsBase = 0u;
            if (FILE* ff = std::fopen(DebugPath("dbg_flags.txt").c_str(), "r")) {
                unsigned a = 0, b = 0;
                const int n = std::fscanf(ff, "%x %x", &a, &b);
                if (n >= 1) g_dbgFlags = a;
                if (n >= 2) g_dbgFlagsBase = b;
                std::fclose(ff);
            }
            if (FILE* zf = std::fopen(DebugPath("dbg_zequal.txt").c_str(), "r")) {
                unsigned v = 2;
                if (std::fscanf(zf, "%u", &v) == 1 && v < 8u) g_dbgZEqual = v;
                std::fclose(zf);
            }
            if (FILE* pf = std::fopen(DebugPath("psprobe.txt").c_str(), "r")) {
                unsigned addr = 0; int cf = -1; char expr[512] = {};
                if (std::fscanf(pf, "%x %d %511[^\n]", &addr, &cf, expr) >= 2) {
                    o.shaderCompiler_.SetPsProbe(addr, cf, expr);
                    std::printf("[VKDUMP] probe ps=%08x cf=%d expr=%s\n", addr, cf, expr);
                }
                std::fclose(pf);
            }
            DumpAllRenderTargets(drawsExecuted);
            const char* e = debug::Value("gpu.dump");
            g_dumpN = e ? uint32_t(std::atoi(e)) : 500u;
            g_dumpFrom = drawsExecuted;
            std::printf("[VKDUMP] signal: dumping %u draws from %llu\n", g_dumpN, (unsigned long long)drawsExecuted);
        } else if (static const bool s_vkDump = debug::Value("gpu.dump") != nullptr; g_dumpFrom == ~0ull && s_vkDump) {
            DumpArm(drawsExecuted, s.vsAddr, s.cb0Base);
        }
    }

    uint32_t pitch = s.cb0Pitch ? s.cb0Pitch : s.cb0Width;
    if (so) { soNoRt = RenderTarget{}; soNoRt.resident = true; }
    RenderTarget* rt = so ? &soNoRt : depthOnlyW ? DepthOnlyTarget(depthOnlyW, depthOnlyH)
                          : GetOrCreateRenderTarget(s.cb0Base, s.cb0Width, s.cb0Height, pitch, s.cb0Format, s.cb0Slice);
    if (!rt) return false;
    if (depthOnlyW) {
        static uint32_t s_doLog = 0;
        if (s_doLog++ < 8) std::printf("[MTL3D-DEPTHONLY] depth %08x %ux%u (colour bound: %08x %ux%u)\n", RegGet(*s.regs, 0x2800Cu) << 8,
                                       depthOnlyW, depthOnlyH, s.cb0Base, s.cb0Width, s.cb0Height);
    }

    rt->guestFmt = s.cb0Format;
    if (s.cb0TileMode == 3u || s.cb0TileMode == 7u || s.cb0Slice != 0u) rt->sliced = true;
    // CB_COLOR0_INFO.NUMBER_TYPE = SRGB. The same storage can subsequently
    // be read as UNORM (e.g. an encoded image passed to the display).
    // The colour target this draw writes: 0, or the one a replay for several render targets is for.
    const uint32_t tgt = s.psColorExport & 7u;
    const bool srgb = !so && !depthOnlyW && rt->fmtKind == 0u &&
                      ((RegGet(*s.regs, 0x280A0u + tgt * 4u) >> 12) & 7u) == 6u;
    if (srgb && !rt->ColorView(true)) return false;
    // Blending. CB_COLOR_CONTROL: bit 7 PER_MRT_BLEND, bits 8-15 TARGET_BLEND_ENABLE (one per target),
    // bits 16-23 ROP3. With PER_MRT_BLEND each target has its own word CB_BLENDn_CONTROL (0x28780 + 4n);
    // without it all targets use one word.
    // ASSUMPTION: that one word is CB_BLEND0_CONTROL. On the R700 family it is CB_BLEND_CONTROL (0x28804),
    // but the console's driver leaves bit 7 clear, never writes 0x28804 and puts its blend state in
    // CB_BLEND0_CONTROL (seen in the Wii U Menu: CB_COLOR_CONTROL 00cc0100, 0x28804 = 0, 0x28780 =
    // 05040504), so on this chip the shared word is word 0. Whether it then reads words 1-7 for the other
    // targets anyway cannot be told from that; a title with different blending per target would show it.
    const bool perMrtBlend = (s.cbColorCtrl & 0x80u) != 0u;
    const uint32_t blendCtrl = RegGet(*s.regs, 0x28780u + (perMrtBlend ? tgt * 4u : 0u));
    const bool blendOn = ((s.cbColorCtrl >> (8u + tgt)) & 1u) != 0u && !(outMode & 0x100u);
    if (!so && ropCode != 0xCCu && FirstUse(3, 64u + (ropCode >> 2)))
        std::printf("[MTL3D-FEATURE] logic operation ROP3=%02x %s (CB_COLOR_CONTROL %08x)\n", ropCode,
                    (outMode & 0x100u) ? "done in the pixel program" : "is not done on this target: drawn as a plain copy", s.cbColorCtrl);
    if ((outMode & 0x200u) && FirstUse(3, 4u)) std::printf("[MTL3D-FEATURE] blending with the pixel program's second colour (word %08x)\n", blendCtrl);
    if (!so && blendOn) {
        if (FirstUse(3, perMrtBlend ? 0u : 1u))
            std::printf("[MTL3D-FEATURE] blend word from %s (CB_COLOR_CONTROL %08x, word %08x, CB_BLEND_CONTROL %08x, CB_BLEND0_CONTROL %08x)\n",
                        perMrtBlend ? "CB_BLENDn_CONTROL (per target)" : "CB_BLEND0_CONTROL (shared)", s.cbColorCtrl, blendCtrl, RegGet(*s.regs, 0x28804u), RegGet(*s.regs, 0x28780u));
        if (tgt != 0u && FirstUse(3, 2u)) std::printf("[MTL3D-FEATURE] blending on colour target %u (word %08x)\n", tgt, blendCtrl);
        auto constFactor = [](uint32_t f) { f &= 0x1Fu; return f == 13u || f == 14u || f == 19u || f == 20u; };
        const bool sep = (blendCtrl >> 29) & 1u;
        if ((constFactor(blendCtrl) || constFactor(blendCtrl >> 8) || (sep && (constFactor(blendCtrl >> 16) || constFactor(blendCtrl >> 24)))) && FirstUse(3, 3u))
            std::printf("[MTL3D-FEATURE] constant-colour blend factor (word %08x, colour %g %g %g %g)\n", blendCtrl,
                        BitsToF32(RegGet(*s.regs, 0x28414u)), BitsToF32(RegGet(*s.regs, 0x28418u)), BitsToF32(RegGet(*s.regs, 0x2841Cu)), BitsToF32(RegGet(*s.regs, 0x28420u)));
    }
    // CB_TARGET_MASK: four write enables per target. CB_COLOR_CONTROL SPECIAL_OP 1 = colour writes off
    // (depth, stencil and sample counting still happen).
    const uint32_t writeMask = ((s.cbColorCtrl >> 4) & 7u) == 1u ? 0u :
                               s.regs->count(0x28238u) ? ((RegGet(*s.regs, 0x28238u) >> (tgt * 4u)) & 0xFu) : 0xFu;
    // The depth buffer the draw will use, as far as the registers say: it decides whether the pass has a
    // stencil plane, which the pipeline has to be built for. (Settled again where the pass is opened.)
    uint32_t dbBaseNow = RegGet(*s.regs, 0x2800Cu) << 8;
    if (dbBaseNow) dbBaseNow |= RegGet(*s.regs, 0x28004u) & 0xFFu;
    const bool wantDb = (s.dbDepthCtrl & 0x7u) != 0u && dbBaseNow != 0u;
    const bool dbStencil = DepthFormatHasStencil(RegGet(*s.regs, 0x28010u));
    // Multisampling: PA_SC_AA_CONFIG.MSAA_NUM_SAMPLES (0x28C04 bits 0-1) is the logarithm of the sample count.
    // The samples are the host's own (RenderTarget::msColor); they are never in guest memory, and a shader that
    // reads single samples of a surface gets the averaged picture (NOT DONE). Eight become the host's most.
    // NOT DONE: PA_SC_AA_MASK. DB_ALPHA_TO_MASK (0x28D44) bit 0 turns the alpha value into a sample mask (with the
    // host's pattern, not the offsets in that register).
    const uint32_t aaLog = RegGet(*s.regs, 0x28C04u) & 3u;
    const uint32_t samples = (!so && aaLog && !IntegerTarget(rt->fmtKind)) ? HostSamples(1u << aaLog) : 1u;
    const bool alphaToMask = samples > 1u && (RegGet(*s.regs, 0x28D44u) & 1u) != 0u;
    if (samples > 1u && FirstUse(5, aaLog))
        std::printf("[MTL3D-FEATURE] multisampling: %u samples asked for, %u drawn (PA_SC_AA_CONFIG %08x, positions %08x %08x, mask %08x, target %08x)\n", 1u << aaLog,
                    samples, RegGet(*s.regs, 0x28C04u), RegGet(*s.regs, 0x28C1Cu), RegGet(*s.regs, 0x28C20u), RegGet(*s.regs, 0x28C48u), rt->cb0Base);
    if (alphaToMask && FirstUse(5, 16u)) std::printf("[MTL3D-FEATURE] alpha to mask (DB_ALPHA_TO_MASK %08x)\n", RegGet(*s.regs, 0x28D44u));
    id<MTLComputePipelineState> soPipe = so ? GetOrCreateSoPipeline(*vs) : nil;
    id<MTLComputePipelineState> esPipe = geo ? GetOrCreateSoPipeline(*in) : nil, gsPipe = geo ? GetOrCreateSoPipeline(*gs) : nil;
    if (geo && (!esPipe || !gsPipe)) return false;
    id<MTLRenderPipelineState> pipe = so ? nil
                                         : GetOrCreatePipeline(*vs, *ps, blendOn, blendCtrl, rt->fmtKind, srgb, writeMask, wantDb && dbStencil, false, samples, alphaToMask);
    if (so ? !soPipe : !pipe) return false;
    if (!so && FirstUse(2, s.primType & 63u))
        std::printf("[MTL3D-FEATURE] primitive type %u (%s, %u vertices)%s\n", s.primType, s.itOp == 0x27u ? "indexed" : "not indexed", s.vtxCount,
                    KnownPrimitive(s.primType) ? "" : ": NOT DONE, such draws are skipped");
    if (!so && !KnownPrimitive(s.primType)) return false;
    tmMark(0);

    if (__builtin_expect(intKick, 0) && !IntegerTarget(rt->fmtKind)) KickIntWrites();
    // 0) Resolve textures first: this may record copies or flush the batch (render-target readback),
    //    which must happen before this draw writes its slices of the ring buffers.
    id<MTLTexture> texs[16];
    id<MTLTexture> cubes[16];
    id<MTLTexture> arrs[16];
    float texScale[84];
    texScale[64] = BitsToF32(RegGet(*s.regs, 0x28438u)); // SX_ALPHA_REF
    texScale[65] = texScale[66] = texScale[67] = 0.0f;
    for (uint32_t i = 0; i < 16u; i++) { // per sampler: DEPTH_COMPARE_FUNCTION (bits 26-28), +8 when it filters (XY_MAG_FILTER, bits 9-11)
        const uint32_t sw0 = RegGet(*s.regs, 0x3C000u + i * 12u);
        texScale[68 + i] = float(((sw0 >> 26) & 7u) | ((((sw0 >> 9) & 7u) != 0u) ? 8u : 0u));
    }
    for (uint32_t slot = 0; slot < 16u; slot++) {
        CachedTexture* ct = (ps->usedTexturesMask & (1u << slot))
            ? GetOrCreateTexture(bus, slot, *s.regs, s.linearCbBases)
            : &dummyTex;
        texs[slot] = ct->tex ? ct->tex : dummyTex.tex;
        texScale[slot * 4 + 0] = ct->su; texScale[slot * 4 + 1] = ct->sv;
        texScale[slot * 4 + 2] = ct->mu; texScale[slot * 4 + 3] = ct->mv;
        cubes[slot] = dummyCube;
        arrs[slot] = dummyArr;
        if (ct->isArray) { // only handed out for array slots; the shader reads those from `texa`
            arrs[slot] = ct->tex;
            texs[slot] = dummyTex.tex;
        }
        if (texDepth[slot] == 0x100u && ct != &dummyTex) {
            if (id<MTLTexture> c = EnsureCube(ct)) cubes[slot] = c;
        }
    }
    // The vertex stage's own texture units: resources 160.., samplers 18..
    id<MTLTexture> vtexs[16];
    float vtexScale[84] = {};
    auto stageTextures = [&](const CompiledShader& sh, uint32_t resource, id<MTLTexture> __strong* tex, float* scale) {
        for (uint32_t slot = 0; slot < 16u; slot++) {
            CachedTexture* ct = (sh.usedTexturesMask & (1u << slot))
                ? GetOrCreateTexture(bus, resource + slot, *s.regs, s.linearCbBases)
                : &dummyTex;
            tex[slot] = (ct->tex && !ct->isArray) ? ct->tex : dummyTex.tex;
            scale[slot * 4 + 0] = ct->su; scale[slot * 4 + 1] = ct->sv;
            scale[slot * 4 + 2] = ct->mu; scale[slot * 4 + 3] = ct->mv;
        }
    };
    if (in->usedTexturesMask) stageTextures(*in, 160u, vtexs, vtexScale);
    // The geometry stage's: resources 336.., samplers 36..
    id<MTLTexture> gtexs[16];
    float gtexScale[84] = {};
    if (geo && gs->usedTexturesMask) stageTextures(*gs, 336u, gtexs, gtexScale);
    if (!rt->resident && IntegerTarget(rt->fmtKind)) rt->resident = true; // integer target: every draw is written back, nothing to load
    if (!rt->resident) {
        const bool r8 = (s.cb0Format == 1u);
        uint8_t* guestCb = bus.GetPhysPtr(s.cb0Base, pitch * s.cb0Height * (r8 ? 1u : 4u));
        if (!guestCb) return false;
        const uint32_t rowBytes = s.cb0Width * RtTexelBytes(rt->fmtKind);
        std::vector<uint8_t> px(size_t(rowBytes) * s.cb0Height, 0); // sliced targets start cleared (guest layout is thick-tiled)
        if (!rt->sliced) {
            std::vector<uint8_t> row8(r8 ? s.cb0Width * 4u : 0u);
            for (uint32_t y = 0; y < s.cb0Height; y++) {
                uint8_t* dstRow = px.data() + size_t(y) * rowBytes;
                if (r8) {
                    for (uint32_t x = 0; x < s.cb0Width; x++) { row8[x*4] = guestCb[y * pitch + x]; row8[x*4+1] = 0; row8[x*4+2] = 0; row8[x*4+3] = 255; }
                    Rgba8RowToRt(rt->fmtKind, row8.data(), dstRow, s.cb0Width);
                } else {
                    Rgba8RowToRt(rt->fmtKind, guestCb + y * pitch * 4u, dstRow, s.cb0Width);
                }
            }
        }
        // The pixels go through a staging texture and a copy recorded in command order, so that work
        // recorded earlier that still uses this target's texture sees it as it was (no wait for the GPU).
        id<MTLTexture> stage = MakeTexture(rt->color.pixelFormat, s.cb0Width, s.cb0Height, MTLTextureUsageShaderRead);
        if (stage) {
            [stage replaceRegion:MTLRegionMake2D(0, 0, s.cb0Width, s.cb0Height) mipmapLevel:0 withBytes:px.data() bytesPerRow:rowBytes];
            CopyTexture(stage, s.cb0Width, s.cb0Height, rt->color, 0);
        } else {
            Flush(5); // the upload below is immediate: everything recorded so far must run first
            [rt->color replaceRegion:MTLRegionMake2D(0, 0, s.cb0Width, s.cb0Height) mipmapLevel:0 withBytes:px.data() bytesPerRow:rowBytes];
        }
        rt->resident = true;
        rt->msSeq = ~0ull; // samples from before are of another picture
    }
    // A draw that samples the target it renders to gets a snapshot of it instead.
    for (uint32_t slot = 0; slot < 16u; slot++) {
        if (texs[slot] != rt->color && texs[slot] != rt->srgbColor) continue;
        if (!rt->selfCopy) rt->selfCopy = MakeTexture(RtPixelFormat(rt->fmtKind), rt->width, rt->height, MTLTextureUsageShaderRead);
        if (!rt->selfCopy) { texs[slot] = dummyTex.tex; continue; }
        stSelfCopies++;
        CopyTexture(rt->color, rt->width, rt->height, rt->selfCopy, 0);
        // Both views alias the same bytes. Copy once, then preserve each
        // sampler's independent FORCE_DEGAMMA choice on the snapshot.
        for (uint32_t k = slot; k < 16u; k++) {
            if (texs[k] == rt->color) texs[k] = rt->selfCopy;
            else if (texs[k] == rt->srgbColor) {
                if (!rt->srgbSelfCopy)
                    rt->srgbSelfCopy = [rt->selfCopy newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
                texs[k] = rt->srgbSelfCopy ?: dummyTex.tex;
            }
        }
        break;
    }
    // gpu.dump.vtx=N: vertices (and uniform block rows) written per dumped draw.
    static const uint32_t s_dumpVtx = [](){ const char* e = debug::Value("gpu.dump.vtx"); return e ? uint32_t(std::atoi(e)) : 8u; }();
    // Debug flag 8: during a frame dump, paint each colour target magenta before the first dumped draw to it,
    // so the per-draw images show which draw produced a pixel even when the title never clears the target.
    if (__builtin_expect(DumpActive(drawsExecuted), 0) && (g_dbgFlags & 8u) && !rt->sliced && rt->fmtKind <= 1u) {
        static std::unordered_set<const void*> s_painted;
        static uint64_t s_last = 0;
        if (drawsExecuted > s_last + 200000u) s_painted.clear();
        s_last = drawsExecuted;
        if (s_painted.insert(rt).second) {
            Flush(6);
            std::vector<uint8_t> row8(size_t(rt->width) * 4u);
            for (size_t i = 0; i < row8.size(); i += 4) { row8[i] = 255; row8[i+1] = 0; row8[i+2] = 255; row8[i+3] = 255; }
            const size_t rb = size_t(rt->width) * RtTexelBytes(rt->fmtKind);
            std::vector<uint8_t> mg(rb * rt->height);
            for (uint32_t y = 0; y < rt->height; y++) Rgba8RowToRt(rt->fmtKind, row8.data(), mg.data() + y * rb, rt->width);
            [rt->color replaceRegion:MTLRegionMake2D(0, 0, rt->width, rt->height) mipmapLevel:0 withBytes:mg.data() bytesPerRow:rb];
        }
    }
    // Start a new batch if this draw might not fit in the remaining ring space.
    if (uboOff + kUboSlice * (geo ? 2u : 1u) > kUboRing || vboOff > kVboRing / 2u || iboOff > kIboRing / 2u || batchDraws >= kMaxBatchDraws) {
        FlushStaging();
    }
    tmMark(1);
    // 1) Upload VS & PS constants (SQ_ALU_CONST: PS=0x30000, VS=0x31000)
    const auto& regs = *s.regs;
    float* vsC = reinterpret_cast<float*>(static_cast<uint8_t*>(uboVs.contents) + uboOff);
    float* psC = reinterpret_cast<float*>(static_cast<uint8_t*>(uboPs.contents) + uboOff);
    // Keep the Metal layout fixed, but only copy registers the shader can read.
    const bool dumpConstants = DumpActive(drawsExecuted);
    auto uploadConstants = [&](float* dst, const CompiledShader& sh, uint32_t wordOffset) {
        const uint32_t words = dumpConstants ? 1024u : sh.aluVec4Count * 4u;
        if (!words) return;
        if (s.aluConsts) {
            std::memcpy(dst, s.aluConsts + wordOffset, words * sizeof(uint32_t));
        } else {
            for (uint32_t i = 0; i < words; i++)
                dst[i] = BitsToF32(RegGet(regs, 0x30000u + (wordOffset + i) * 4u));
        }
    };
    uploadConstants(psC, *ps, 0);
    uploadConstants(vsC, *in, 1024);
    // KCACHE uniform blocks:
    // R700 / Latte uses SQ_ALU_CONST_CACHE_PS_0..15 (0x28940 + b*4, value = addr >> 8)
    // and SQ_ALU_CONST_CACHE_VS_0..15 (0x28980 + b*4, value = addr >> 8),
    // with sizes in SQ_ALU_CONST_BUFFER_SIZE_PS/VS (0x28140 / 0x28180, units of 256 bytes).
    // Each shader packs the blocks it reads back to back after C[256] (CompiledShader::ubOff / ubCnt).
    auto uploadUboBlocks = [&](float* dst, uint32_t cacheRegBase, uint32_t sizeRegBase, const CompiledShader& sh) {
        for (uint32_t b = 0; b < 16u; b++) {
            uint32_t want = sh.ubCnt[b]; // vec4s
            if (!want) continue;
            float* blockDst = dst + (256u + sh.ubOff[b]) * 4u;
            uint32_t addr = RegGet(regs, cacheRegBase + b * 4u) << 8;
            uint32_t sz256 = RegGet(regs, sizeRegBase + b * 4u);
            uint32_t have = addr ? ((sz256 > 0) ? std::min(sz256 * 16u, want) : want) : 0u;
            const uint8_t* ptr = have ? bus.GetPhysPtr(addr, have * 16u) : nullptr;
            if (!ptr) have = 0;
            // GX2 uniform blocks are endian-swapped by the app (GX2EndianSwap): memory is already GPU-native LE.
            if (have) std::memcpy(blockDst, ptr, have * 16u);
            if (have < want) std::memset(blockDst + have * 4u, 0, (want - have) * 16u);
        }
    };
    uploadUboBlocks(vsC, 0x28980u, 0x28180u, *in);
    uploadUboBlocks(psC, 0x28940u, 0x28140u, *ps);
    // Bytes of this draw's slice in both rings (rounded up to 256).
    const size_t uboThis = uboOff;
    uboOff += ((256u + std::max<size_t>(std::max(in->ubTotal, ps->ubTotal), 1u)) * 16u + 255u) & ~size_t(255);
    // The geometry program's uniform blocks (SQ_ALU_CONST_CACHE_GS_0 0x289C0, sizes 0x281C0) go in a slice of
    // their own. It has no constant registers: the chip's file holds the pixel and the vertex program's only.
    const size_t uboGeo = uboOff;
    if (geo) {
        float* gsC = reinterpret_cast<float*>(static_cast<uint8_t*>(uboVs.contents) + uboGeo);
        std::memset(gsC, 0, size_t(gs->aluVec4Count) * 16u);
        uploadUboBlocks(gsC, 0x289C0u, 0x281C0u, *gs);
        uboOff += ((256u + std::max<size_t>(gs->ubTotal, 1u)) * 16u + 255u) & ~size_t(255);
    }
    batchDraws++;
    stDraws++;
    {
        static const bool s_stats = debug::Value("gpu.stats") != nullptr;
        if (profOn) {
            profDraws++;
            std::snprintf(profKey, sizeof profKey, "rt %08x %ux%u k%u ps %p", rt->cb0Base, rt->width, rt->height, rt->fmtKind, (const void*)ps);
            {
                static std::unordered_set<const void*> s_dumped;
                if (s_dumped.insert(ps).second) {
                    char fn[1024];
                    std::snprintf(fn, sizeof fn, "%s/psdump/%p.metal", DebugDir().c_str(), (const void*)ps);
                    if (FILE* f = std::fopen(fn, "w")) { std::fputs(ps->source.c_str(), f); std::fclose(f); }
                }
            }
            if ((stDraws % 5000u) == 0) ProfReport();
        }
        if (s_stats && (stDraws % 5000u) == 0) {
            std::printf("[MTL3D-STAT] per 5000 draws: passes=%llu copies=%llu (self=%llu depth=%llu slice=%llu alias=%llu) cubeMips=%llu\n",
                        (unsigned long long)stPasses, (unsigned long long)stCopies, (unsigned long long)stSelfCopies,
                        (unsigned long long)stDepthCopies, (unsigned long long)stSliceCopies, (unsigned long long)stAliasCopies, (unsigned long long)stMips);
            std::printf("[MTL3D-STAT]   waited %.0f ms in %llu flushes; GPU executed %.0f ms, driver scheduling %.0f ms\n",
                        stWaitSecs * 1e3, (unsigned long long)stWaits, stGpuSecs * 1e3, stKernSecs * 1e3);
            stWaitSecs = stGpuSecs = stKernSecs = 0; stWaits = 0;
            stPasses = stCopies = stSelfCopies = stMips = stDepthCopies = stSliceCopies = stAliasCopies = 0;
        }
    }
    if (__builtin_expect(DumpActive(drawsExecuted), 0)) {
        MakeDebugDir("vkdump");
        char path[1024];
        std::snprintf(path, sizeof path, "%s/vkdump/draw%04llu.ubo", DebugDir().c_str(), (unsigned long long)drawsExecuted);
        if (FILE* f = std::fopen(path, "w")) {
            for (uint32_t b = 0; b < 16; b++) {
                for (uint32_t k = 0; k < std::min(in->ubCnt[b], s_dumpVtx > 8u ? 1024u : 20u); k++) {
                    const float* q = vsC + (256u + in->ubOff[b] + k) * 4u;
                    uint32_t hx[4]; std::memcpy(hx, q, 16);
                    std::fprintf(f, "VS U[%u][%u] = %g %g %g %g  (%08x %08x %08x %08x) @%08x\n", b, k, q[0], q[1], q[2], q[3], hx[0], hx[1], hx[2], hx[3],
                                 RegGet(regs, 0x28980u + b * 4u) << 8);
                }
            }
            for (uint32_t b = 0; b < 16; b++) {
                for (uint32_t k = 0; k < std::min(ps->ubCnt[b], 32u); k++) {
                    const float* q = psC + (256u + ps->ubOff[b] + k) * 4u;
                    std::fprintf(f, "PS U[%u][%u] = %g %g %g %g\n", b, k, q[0], q[1], q[2], q[3]);
                }
            }
            std::fclose(f);
        }
    }

    tmMark(2);
    // 2) Index buffer: guest indices are copied as 32-bit; the primitive types Metal lacks are turned into
    //    its own here (the list is at MapPrimitive). Also determines the highest vertex referenced.
    const bool indexed = (s.itOp == 0x27u && s.indexAddr != 0);
    const uint32_t idxLo = s.indexAddr & ~3u;
    const uint8_t* idxHost = indexed
        ? bus.GetPhysPtr(idxLo, (s.indexAddr - idxLo) + std::min<uint32_t>(s.vtxCount, 262144u) * (s.indexType == 0 ? 2u : 4u) + 4u)
        : nullptr;
    const HostReader idxRd{idxHost, idxLo};
    auto guestIndex = [&](uint32_t i) -> uint32_t {
        if (!indexed) return i;
        // Read16/Read32 give the big-endian value, which is what the chip sees with SWAP_MODE set.
        uint32_t v;
        if (idxHost) v = (s.indexType == 0) ? uint32_t(idxRd.Read16(s.indexAddr + i * 2u)) : idxRd.Read32(s.indexAddr + i * 4u);
        else v = (s.indexType == 0) ? uint32_t(bus.Read16(s.indexAddr + i * 2u)) : bus.Read32(s.indexAddr + i * 4u);
        if (s.indexSwap == 0u) v = (s.indexType == 0) ? uint32_t(__builtin_bswap16(uint16_t(v))) : __builtin_bswap32(v);
        return v;
    };
    uint32_t maxVtx = s.vtxCount;
    uint32_t drawCount = s.vtxCount;
    bool useIbo = indexed;
    uint32_t* idxDst = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(ibo.contents) + iboOff);
    // VGT_MULTI_PRIM_IB_RESET_EN / RESET_INDX: compare after index byte
    // swapping, before applying BASE_VTX. Metal takes a fixed all-ones
    // marker in the *host* index width, even for a 16-bit guest strip.
    const bool restart = indexed && (RegGet(regs, 0x28A94u) & 1u);
    const uint32_t resetIndex = restart ? RegGet(regs, 0x2840Cu) : 0u;
    // Rectangle list: the vertices made up for the fourth corners follow the guest's own, one per rectangle.
    uint32_t rectCount = 0, rectBase = 0;
    const uint32_t idxN = std::min<uint32_t>(s.vtxCount, 262144u);
    auto take = [&](uint32_t i) { const uint32_t v = guestIndex(i); maxVtx = std::max(maxVtx, v + 1u); idxDst[drawCount++] = v; };
    uint32_t geoPrims = 0; // input primitives of the geometry stage, one instance's
    if (geo) {
        // The geometry program gets whole primitives: the index list holds the vertices of each.
        const uint32_t room = uint32_t((kIboRing - iboOff) / 4u);
        geoPrims = AssemblePrimitives(s.primType, idxN, guestIndex, [&](uint32_t i) { return restart && guestIndex(i) == resetIndex; }, idxDst, room);
        if (!geoPrims) { if (so) s.streamOut->count = 0; return true; }
        drawCount = geoPrims * GeometryInput(s.primType);
        maxVtx = 0;
        for (uint32_t i = 0; i < drawCount; i++) maxVtx = std::max(maxVtx, std::min(idxDst[i], 0xFFFFFFFEu) + 1u);
        useIbo = true;
    } else if (s.primType == 19u) {
        // Each 4-vertex quad (v0,v1,v2,v3) becomes 2 triangles (v0,v1,v2, v0,v2,v3)
        uint32_t nQuads = std::min<uint32_t>(s.vtxCount / 4u, 262144u / 6u);
        if (!nQuads) return true;
        maxVtx = 0;
        for (uint32_t q = 0; q < nQuads; q++) {
            uint32_t v[4];
            for (uint32_t k = 0; k < 4u; k++) {
                v[k] = guestIndex(q * 4u + k);
                if (v[k] + 1u > maxVtx) maxVtx = v[k] + 1u;
            }
            idxDst[q * 6u + 0u] = v[0];
            idxDst[q * 6u + 1u] = v[1];
            idxDst[q * 6u + 2u] = v[2];
            idxDst[q * 6u + 3u] = v[0];
            idxDst[q * 6u + 4u] = v[2];
            idxDst[q * 6u + 5u] = v[3];
        }
        drawCount = nQuads * 6u;
        useIbo = true;
    } else if (s.primType == 5u || s.primType == 21u) {
        // Fan or polygon (v0, v1, ..., vn) becomes triangles (v0, vi, vi+1)
        uint32_t n = std::min<uint32_t>(s.vtxCount, 262144u / 3u);
        uint32_t v0 = 0, prev = 0, run = 0;
        maxVtx = drawCount = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t cur = guestIndex(i);
            if (restart && cur == resetIndex) { run = 0; continue; }
            maxVtx = std::max(maxVtx, cur + 1u);
            if (!run) v0 = cur;
            if (run >= 2) {
                idxDst[drawCount++] = v0;
                idxDst[drawCount++] = prev;
                idxDst[drawCount++] = cur;
            }
            prev = cur;
            ++run;
        }
        if (!drawCount) return true;
        useIbo = true;
    } else if (s.primType == 17u) {
        // Rectangle list: three vertices give three corners of a rectangle (v0, v1, v2 in order around it),
        // and the chip adds the fourth, v0 - v1 + v2, after the vertex shader. Here the fourth is a vertex
        // of its own (index rectBase + r) and the rectangle is drawn as (v0,v1,v2) (v0,v2,v3).
        // ASSUMPTION / stand-in: the made-up vertex gets its *inputs* from v0 - v1 + v2 (see the vertex
        // block below), which gives the chip's result only when the vertex shader is linear in them (the
        // usual case: positions and texture coordinates passed through or scaled). A shader that takes its
        // corners from the vertex number sees the number rectBase + r. To be replaced by doing the sum on
        // the shader's outputs.
        const uint32_t nRects = std::min<uint32_t>(s.vtxCount / 3u, 262144u / 6u);
        if (!nRects) return true;
        maxVtx = drawCount = 0;
        for (uint32_t i = 0; i < nRects * 3u; i++) maxVtx = std::max(maxVtx, guestIndex(i) + 1u);
        if (maxVtx + nRects > 65536u) return true; // more than the vertex block below holds
        rectBase = maxVtx; rectCount = nRects;
        for (uint32_t r = 0; r < nRects; r++) {
            const uint32_t v0 = guestIndex(r * 3u), v1 = guestIndex(r * 3u + 1u), v2 = guestIndex(r * 3u + 2u);
            idxDst[drawCount++] = v0; idxDst[drawCount++] = v1; idxDst[drawCount++] = v2;
            idxDst[drawCount++] = v0; idxDst[drawCount++] = v2; idxDst[drawCount++] = rectBase + r;
        }
        useIbo = true;
    } else if (s.primType == 18u) {
        // Line loop: a line strip that ends where it began. With a restart index, each run is its own loop.
        maxVtx = drawCount = 0;
        uint32_t first = 0, run = 0;
        auto close = [&] { if (run >= 2u) idxDst[drawCount++] = first; if (run) idxDst[drawCount++] = UINT32_MAX; run = 0; };
        for (uint32_t i = 0; i < idxN; i++) {
            const uint32_t cur = guestIndex(i);
            if (restart && cur == resetIndex) { close(); continue; }
            if (!run) first = cur;
            maxVtx = std::max(maxVtx, cur + 1u);
            idxDst[drawCount++] = cur;
            ++run;
        }
        close();
        if (drawCount < 3u) return true;
        useIbo = true;
    } else if (s.primType >= 10u && s.primType <= 13u) {
        // Lists and strips with adjacency: the adjacent vertices are for a geometry shader only; without
        // one the primitive is the plain line or triangle. (A restart index is not looked for here.)
        maxVtx = drawCount = 0;
        if (s.primType == 10u)      for (uint32_t i = 0; i + 4u <= idxN; i += 4u) { take(i + 1u); take(i + 2u); }  // line: 2nd and 3rd of 4
        else if (s.primType == 11u) for (uint32_t i = 1; i + 1u < idxN; i++) take(i);                               // strip without its two ends
        else if (s.primType == 12u) for (uint32_t i = 0; i + 6u <= idxN; i += 6u) { take(i); take(i + 2u); take(i + 4u); } // triangle: every other of 6
        else                        for (uint32_t i = 0; i < idxN; i += 2u) take(i);                                 // strip: every other vertex
        if (drawCount < (MapPrimitive(s.primType) == MTLPrimitiveTypeTriangle || MapPrimitive(s.primType) == MTLPrimitiveTypeTriangleStrip ? 3u : 2u)) return true;
        useIbo = true;
    } else if (indexed) {
        uint32_t cnt = std::min<uint32_t>(s.vtxCount, 262144u);
        maxVtx = 0;
        const bool stripReset = restart && (s.primType == 3u || s.primType == 6u || s.primType == 20u);
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t idx = guestIndex(i);
            if (stripReset && idx == resetIndex) {
                idxDst[i] = UINT32_MAX;
                continue;
            }
            idxDst[i] = idx;
            if (idx + 1u > maxVtx) maxVtx = idx + 1u;
        }
        drawCount = cnt;
        if (!maxVtx) return true;
        static const bool ranges = debug::Value("gpu.ranges") != nullptr;
        if (ranges && s.primType == 6u) {
            static int reports = 0;
            if (reports++ < 12 || reports % 5000 == 0)
                std::printf("[STRIP] enabled=%d reset=%x span=%u count=%u\n", stripReset, resetIndex, maxVtx, cnt);
        }
    }

    tmMark(3);
    // 3) Pack vertex attributes into an interleaved float4[] vertex buffer
    uint32_t nAttribs = uint32_t(std::min<size_t>(in->attribs.size(), 16u));
    const size_t iboThis = iboOff;
    const size_t vboThis = vboOff;
    size_t instThis = 0;
    bool hasInst = false;
    float* vBase = reinterpret_cast<float*>(static_cast<uint8_t*>(vbo.contents) + vboOff);
    id<MTLBuffer> vtxBuf = vbo; // where this draw's per-vertex block lives: the ring, or a cached mesh buffer
    size_t vtxOff = vboThis;
    bool meshHit = false;
    if (useIbo) iboOff += (size_t(drawCount) * 4u + 255u) & ~size_t(255u);
    if (nAttribs > 0) {
        uint32_t vCount = std::min<uint32_t>(maxVtx, 65536u);
        if (rectCount && vCount != rectBase) rectCount = 0; // (cannot happen: checked where the indices were made)
        // Per attribute: guest buffer base and stride (constant across the draw)
        uint32_t attrBase[16], attrStride[16];
        for (uint32_t a = 0; a < nAttribs; a++) {
            const auto& ad = in->attribs[a];
            // On Latte/GX2, VS vertex buffers live at SQ_VS_ATTRIB_RESOURCE_BASE = 320 (idx 0x8C0 = 320*7)
            uint32_t rOff = 0x38000u + (320u + ad.bufferId) * 7u * 4u;
            uint32_t baseAddr = RegGet(regs, rOff + 0);
            if (baseAddr == 0) {
                rOff = 0x38000u + (160u + ad.bufferId) * 7u * 4u;
                baseAddr = RegGet(regs, rOff + 0);
            }
            attrBase[a] = baseAddr;
            attrStride[a] = (RegGet(regs, rOff + 8) >> 8) & 0x7FFu; // stride 0 = constant attribute
        }
        {
            static const bool s_noMeshCache = debug::Value("gpu.nomeshcache") != nullptr;
            const size_t blockBytes = size_t(vCount + rectCount) * nAttribs * 16u;
            bool cacheable = !s_noMeshCache && vCount >= 8u && !rectCount;
            uint64_t key = 1469598103934665603ull, h = 0x12345678ull;
            auto mix = [&](uint64_t v) { key = (key ^ v) * 1099511628211ull; };
            mix(vCount); mix(nAttribs); mix(s.baseVertex);
            struct Span { uint32_t base, stride, lo, hi; };
            Span spans[16];
            uint32_t nSpans = 0;
            for (uint32_t a = 0; a < nAttribs && cacheable; a++) {
                const auto& ad = in->attribs[a];
                mix(uint64_t(ad.perInstance) | uint64_t(ad.dataFmt) << 8 | uint64_t(ad.numFmt) << 16 | uint64_t(ad.isSigned) << 24 |
                    uint64_t(ad.endianSwap) << 32 | uint64_t(ad.offset) << 40);
                if (ad.perInstance) continue;
                mix(attrBase[a]); mix(attrStride[a]);
                if (attrBase[a] == 0) continue;
                // Cover the aligned loads of the first through last vertex, even
                // when the attribute offset extends beyond a single stride.
                const uint32_t stride = attrStride[a];
                const uint32_t first = attrBase[a] + ad.offset + s.baseVertex * stride;
                const uint32_t lo = first & ~3u;
                const uint64_t end = uint64_t(first) + (vCount - 1u) * stride + 16u;
                if (end > UINT32_MAX) { cacheable = false; break; }
                uint32_t k = 0;
                while (k < nSpans && (spans[k].base != attrBase[a] || spans[k].stride != stride)) ++k;
                if (k == nSpans) spans[nSpans++] = {attrBase[a], stride, lo, uint32_t(end)};
                else {
                    spans[k].lo = std::min(spans[k].lo, lo);
                    spans[k].hi = std::max(spans[k].hi, uint32_t(end));
                }
            }
            for (uint32_t k = 0; k < nSpans && cacheable; ++k) {
                const auto& span = spans[k];
                const uint32_t len = span.hi - span.lo;
                if (len > (65536u * 2048u + 65536u)) { cacheable = false; break; } // wrapped guest address
                const uint8_t* hp = bus.GetPhysPtr(span.lo, len);
                if (!hp) { cacheable = false; break; }
                h = Crc4(hp, len, h);
            }
            if (cacheable) {
                auto [it, inserted] = meshCache.try_emplace(key);
                MeshEntry& me = it->second;
                if (inserted) {
                    meshOrder.push_back(key);
                    me.position = std::prev(meshOrder.end());
                    if (meshOrder.size() > kMeshEntries) EvictOldestMesh();
                } else {
                    meshOrder.splice(meshOrder.end(), meshOrder, me.position);
                }
                if (me.hash == h && me.buf) {
                    meshHit = true;
                } else if (!inserted && me.hash == h && blockBytes <= kMeshCacheBytes) {
                    while (meshBytes + blockBytes > kMeshCacheBytes) EvictOldestMesh();
                    me.buf = [dev newBufferWithLength:std::max<size_t>(blockBytes, 16u) options:MTLResourceStorageModeShared];
                    me.bytes = me.buf ? blockBytes : 0;
                    meshBytes += me.bytes;
                } else {
                    if (me.buf) { meshBytes -= me.bytes; me.buf = nil; me.bytes = 0; } // the guest changed the mesh
                    me.hash = h;
                }
                if (me.buf) { vtxBuf = me.buf; vtxOff = 0; vBase = reinterpret_cast<float*>(me.buf.contents); }
            }
            if (vtxBuf == vbo) vboOff += (blockBytes + 255u) & ~size_t(255u);
        }
        // Per-instance attributes (fetch type 1) are packed as one record per instance, after the vertices.
        bool anyInst = false;
        for (uint32_t a = 0; a < nAttribs; a++) anyInst |= in->attribs[a].perInstance;
        if (anyInst) {
            const uint32_t iCount = std::min<uint32_t>(std::max<uint32_t>(s.numInstances, 1u), 16384u);
            instThis = vboOff;
            float* iBase = reinterpret_cast<float*>(static_cast<uint8_t*>(vbo.contents) + vboOff);
            vboOff += (size_t(iCount) * nAttribs * 16u + 255u) & ~size_t(255u);
            for (uint32_t a = 0; a < nAttribs; a++) {
                const auto& ad = in->attribs[a];
                if (!ad.perInstance) continue;
                for (uint32_t i = 0; i < iCount; i++) {
                    float* dst4 = iBase + (i * nAttribs + a) * 4u;
                    if (attrBase[a] == 0) { dst4[0] = dst4[1] = dst4[2] = 0.0f; dst4[3] = 1.0f; }
                    else ReadVertexAttrib(bus, attrBase[a] + ad.offset + (i + s.startInstance) * attrStride[a], ad, dst4);
                }
            }
            hasInst = true;
        }
        for (uint32_t a = 0; a < nAttribs && !meshHit; a++) {
            const auto& ad = in->attribs[a];
            if (ad.perInstance) continue;
            if (attrBase[a] == 0) {
                for (uint32_t v = 0; v < vCount; v++) {
                    float* dst4 = vBase + (v * nAttribs + a) * 4u;
                    dst4[0] = 0.0f; dst4[1] = 0.0f; dst4[2] = 0.0f; dst4[3] = 1.0f;
                }
                continue;
            }
            // One host pointer for the attribute's whole span when it is plain RAM.
            const uint32_t first = attrBase[a] + ad.offset + s.baseVertex * attrStride[a];
            const uint32_t lo = first & ~3u;
            const uint32_t span = (first - lo) + (vCount ? (vCount - 1u) * attrStride[a] : 0u) + 20u;
            const uint8_t* hp = bus.GetPhysPtr(lo, span);
            if (hp) {
                HostReader hr{hp, lo};
                for (uint32_t v = 0; v < vCount; v++)
                    ReadVertexAttrib(hr, first + v * attrStride[a], ad, vBase + (v * nAttribs + a) * 4u);
            } else {
                for (uint32_t v = 0; v < vCount; v++)
                    ReadVertexAttrib(bus, first + v * attrStride[a], ad, vBase + (v * nAttribs + a) * 4u);
            }
        }
        // Rectangle list: the fourth corner's inputs, v0 - v1 + v2 component by component (see the index
        // buffer above for what this stands in for).
        for (uint32_t r = 0; r < rectCount; r++) {
            const uint32_t* tri = idxDst + size_t(r) * 6u;
            float* out = vBase + size_t(rectBase + r) * nAttribs * 4u;
            for (uint32_t k = 0; k < nAttribs * 4u; k++)
                out[k] = vBase[size_t(tri[0]) * nAttribs * 4u + k] - vBase[size_t(tri[1]) * nAttribs * 4u + k] + vBase[size_t(tri[2]) * nAttribs * 4u + k];
        }
    }

    {   // gpu.dump=N: dump shader source + first vertices of N draws to <debug folder>/vkdump/
        static const uint64_t s_rtDumpAt = [](){ const char* e = debug::Value("gpu.dump.targets.at"); return e ? uint64_t(std::atoll(e)) : ~0ull; }();
        if (__builtin_expect(drawsExecuted == s_rtDumpAt, 0)) DumpAllRenderTargets(drawsExecuted);
        if (__builtin_expect(DumpActive(drawsExecuted), 0)) {
            char path[1024];
            std::snprintf(path, sizeof(path), "%s/vkdump/draw%04llu.txt", DebugDir().c_str(), (unsigned long long)drawsExecuted);
            if (FILE* f = std::fopen(path, "w")) {
                std::fprintf(f, "cb0=%08x %ux%u fmt=%u prim=%u vtx=%u itOp=%02x vs=%08x ps=%08x fs=%08x nAttribs=%u ctrl=%08x blend=%08x depth=%08x\n",
                             s.cb0Base, s.cb0Width, s.cb0Height, s.cb0Format, s.primType, s.vtxCount, s.itOp,
                             s.vsAddr, s.psAddr, s.fsAddr, nAttribs, s.cbColorCtrl, blendCtrl, s.dbDepthCtrl);
                const float* vv = vBase;
                for (uint32_t v = 0; v < std::min<uint32_t>(maxVtx, s_dumpVtx); v++) {
                    std::fprintf(f, "v%u:", v);
                    for (uint32_t a = 0; a < nAttribs; a++)
                        std::fprintf(f, " [%g %g %g %g]", vv[(v*nAttribs+a)*4], vv[(v*nAttribs+a)*4+1], vv[(v*nAttribs+a)*4+2], vv[(v*nAttribs+a)*4+3]);
                    std::fprintf(f, "\n");
                }
                for (uint32_t c = 0; c < 24u; c++)
                    std::fprintf(f, "VS C[%u] = %g %g %g %g\n", c, vsC[c*4], vsC[c*4+1], vsC[c*4+2], vsC[c*4+3]);
                for (uint32_t c = 0; c < 16u; c++) {
                    uint32_t b[4]; std::memcpy(b, psC + c * 4u, 16);
                    std::fprintf(f, "PS C[%u] = %g %g %g %g  (%08x %08x %08x %08x)\n", c, psC[c*4], psC[c*4+1], psC[c*4+2], psC[c*4+3], b[0], b[1], b[2], b[3]);
                }
                const uint32_t rl[] = {0x2843C,0x28440,0x28444,0x28448,0x2844C,0x28450,0x28818,0x28204,0x28208,0x28240,0x28244,
                                       0x28250,0x28254,0x28030,0x28034,0x28200,0x28800,0x28810,0x28814,0x28A0C,0x28A04,0x2800C,0x28000,0x28D0C,0x28DF8,0x28E00,0x28E04,0x28E08,0x28E0C,0x28B78,0x28B7C,0x28B80,
                                       0x28238,0x2823C,0x28780,0x28804,0x28808,0x28410,0x28438,
                                       0x28010,0x28430,0x28434,0x28028,0x28414,0x28418,0x2841C,0x28420,0x28C04,0x28784};
                for (uint32_t r : rl) std::fprintf(f, "reg %05x = %08x (%g)\n", r, RegGet(regs, r), BitsToF32(RegGet(regs, r)));
                std::fprintf(f, "ALU_CONST_CACHE VS:");
                for (uint32_t b = 0; b < 16; b++) std::fprintf(f, " %08x/%x", RegGet(regs, 0x28980u + b * 4u), RegGet(regs, 0x28180u + b * 4u));
                std::fprintf(f, "\nALU_CONST_CACHE PS:");
                for (uint32_t b = 0; b < 16; b++) std::fprintf(f, " %08x/%x", RegGet(regs, 0x28940u + b * 4u), RegGet(regs, 0x28140u + b * 4u));
                std::fprintf(f, "\nusedConstMask vs=%04x ps=%04x\nresources:", vs->usedConstMask, ps->usedConstMask);
                for (uint32_t r = 0; r < 512; r++) {
                    uint32_t rw2 = RegGet(regs, 0x38000u + r * 28u + 8u);
                    uint32_t rw0 = RegGet(regs, 0x38000u + r * 28u);
                    if (rw2 || rw0) std::fprintf(f, " [%u]%08x,%08x", r, rw0, rw2);
                }
                std::fprintf(f, "\nSQ_VTX_SEMANTIC:");
                for (uint32_t n = 0; n < 32u; n++) std::fprintf(f, " %02x", RegGet(regs, 0x28380u + n * 4u));
                std::fprintf(f, "\nattribs:");
                for (const auto& a : in->attribs) std::fprintf(f, " [R%u buf%u off%u fmt%u sel%u%u%u%u]", a.dstGpr, a.bufferId, a.offset, a.dataFmt, a.dstSel[0], a.dstSel[1], a.dstSel[2], a.dstSel[3]);
                std::fprintf(f, "\n");
                for (uint32_t t = 0; t < 8; t++) {
                    uint32_t b = 0x38000u + t * 7u * 4u;
                    uint32_t tw0 = RegGet(regs,b), tw1 = RegGet(regs,b+4), tw2 = RegGet(regs,b+8), tw4 = RegGet(regs,b+16);
                    if (tw2 == 0) continue;
                    uint32_t tW = ((tw0 >> 19) & 0x1FFFu) + 1u, tH = (tw1 & 0x1FFFu) + 1u, tFmt = (tw1 >> 26) & 0x3Fu, tTile = (tw0 >> 3) & 0xFu;
                    uint32_t tPitch = (((tw0 >> 8) & 0x7FFu) + 1u) * 8u, tDim = tw0 & 7u;
                    bool isRt = s.linearCbBases && s.linearCbBases->count(tw2 << 8) != 0;
                    std::fprintf(f, "PS tex%u: %08x %08x %08x %08x %08x  addr=%08x %ux%u pitch=%u fmt=%u tile=%u dim=%u%s\n", t, tw0, tw1, tw2, RegGet(regs,b+12), tw4,
                                 tw2 << 8, tW, tH, tPitch, tFmt, tTile, tDim, isRt ? " RT" : "");
                    if (isRt || tDim != 1u || tW > 2048u || tH > 2048u) continue;
                    char tn[1024]; std::snprintf(tn, sizeof tn, "%s/vkdump/tex_%08x_%ux%u_f%u.ppm", DebugDir().c_str(), tw2 << 8, tW, tH, tFmt);
                    if (FILE* chk = std::fopen(tn, "rb")) { std::fclose(chk); continue; }
                    std::vector<uint8_t> px;
                    uint32_t tAddr = (tTile >= 4u) ? ((tw2 & ~7u) << 8) : (tw2 << 8);
                    UntileTextureToRgba8(bus, tAddr, tW, tH, tPitch, tFmt, tTile, (tTile >= 4u) ? (tw2 & 7u) : 0u, tw4, px);
                    if (px.size() < size_t(tW) * tH * 4u) continue;
                    if (FILE* tf = std::fopen(tn, "wb")) {
                        std::fprintf(tf, "P6\n%u %u\n255\n", tW, tH);
                        for (size_t i = 0; i < size_t(tW) * tH; i++) std::fwrite(&px[i * 4], 1, 3, tf);
                        std::fclose(tf);
                    }
                    std::snprintf(tn, sizeof tn, "%s/vkdump/tex_%08x_%ux%u_f%u.a.pgm", DebugDir().c_str(), tw2 << 8, tW, tH, tFmt);
                    if (FILE* tf = std::fopen(tn, "wb")) {
                        std::fprintf(tf, "P5\n%u %u\n255\n", tW, tH);
                        for (size_t i = 0; i < size_t(tW) * tH; i++) std::fwrite(&px[i * 4 + 3], 1, 1, tf);
                        std::fclose(tf);
                    }
                }
                std::fprintf(f, "---- VS ----\n%s\n---- PS ----\n%s\n", in->source.c_str(), ps->source.c_str());
                if (geo) std::fprintf(f, "---- GS ----\n%s\n---- COPY ----\n%s\n", gs->source.c_str(), vs->source.c_str());
                std::fclose(f);
            }
        }
    }

    tmMark(4);
    // The geometry stage's two passes (see shader.h). A draw that would need more room than kGeoBytes for the
    // second ring is done in parts: this one takes the primitives from s.geoFirstPrim on, and the rest follows at the end.
    GeometryParams gp;
    uint32_t geoPart = 0, geoLeft = 0;
    if (geo) {
        constexpr uint64_t kGeoBytes = 128ull << 20;
        const uint32_t inst = std::min<uint32_t>(std::max<uint32_t>(s.numInstances, 1u), 16384u);
        const uint32_t outType = RegGet(regs, 0x28A6Cu) & 0x3Fu, gsItem = RegGet(regs, 0x288ACu) & 0x7FFFu;
        gp.esItem = RegGet(regs, 0x288A8u) & 0x7FFFu;
        gp.vertItem = RegGet(regs, 0x288C8u) & 0x7FFFu;
        gp.perOut = outType == 0u ? 1u : outType == 1u ? 2u : 3u;
        gp.perPrim = GeometryInput(s.primType);
        gp.prims = geoPrims;
        gp.firstPrim = s.geoFirstPrim;
        gp.vertices = std::min<uint32_t>(maxVtx, 65536u);
        // The room a primitive has: its part of the second ring, and no more than the cut mode (VGT_GS_MODE bits
        // 3-4) or, where it is set, VGT_GS_MAX_VERT_OUT (0x28B38) allows.
        if (gp.vertItem) gp.maxVerts = std::min(gsItem / gp.vertItem, 1024u >> ((RegGet(regs, 0x28A40u) >> 3) & 3u));
        if (const uint32_t m = RegGet(regs, 0x28B38u) & 0x7FFu) gp.maxVerts = std::min(gp.maxVerts, m);
        const uint64_t total = uint64_t(geoPrims) * inst, esBytes = uint64_t(gp.vertices) * inst * gp.esItem * 4u;
        if (FirstUse(7, outType))
            std::printf("[MTL3D-FEATURE] geometry program %08x: %llu primitives of %u vertices, up to %u vertices each (output type %u, %u / %u dwords a vertex)\n",
                        s.gsAddr, (unsigned long long)total, gp.perPrim, gp.maxVerts, outType, gp.esItem, gp.vertItem);
        if (!gp.maxVerts || !gp.vertices || outType > 2u || total > 0xFFFFFFFFull || esBytes > (1ull << 30) || s.geoFirstPrim >= total) {
            if (FirstUse(7, 8u)) std::printf("[MTL3D] geometry draw left out: registers make no sense or it is too large (ring items %u / %u, output type %u, %llu primitives)\n",
                                             gp.vertItem, gsItem, outType, (unsigned long long)total);
            return false;
        }
        const uint64_t primBytes = uint64_t(gp.maxVerts) * (gp.vertItem + gp.perOut) * 4u;
        geoPart = uint32_t(std::min<uint64_t>(total - s.geoFirstPrim, std::max<uint64_t>(kGeoBytes / primBytes, 1u)));
        geoLeft = uint32_t(total - s.geoFirstPrim) - geoPart;
        auto need = [&](id<MTLBuffer> __strong& b, uint64_t bytes) {
            if (!b || b.length < bytes) b = [dev newBufferWithLength:std::max<uint64_t>(bytes, 1u << 20) options:MTLResourceStorageModeShared];
            return b != nil;
        };
        if (!need(geoRing1, esBytes) || !need(geoRing2, uint64_t(geoPart) * gp.maxVerts * gp.vertItem * 4u) ||
            !need(geoList, uint64_t(geoPart) * gp.maxVerts * gp.perOut * 4u)) return false;
        EndEncoder();
        id<MTLComputeCommandEncoder> e = [Batch() computeCommandEncoder];
        if (!e) return false;
        auto bindTextures = [&](const CompiledShader& sh, id<MTLTexture> __strong* tex, float* scale, uint32_t firstSampler) {
            if (!sh.usedTexturesMask) return;
            id<MTLSamplerState> smps[16];
            for (uint32_t i = 0; i < 16u; i++) smps[i] = GuestSampler(*s.regs, 0x3C000u + (firstSampler + i) * 12u);
            [e setTextures:tex withRange:NSMakeRange(0, 16)];
            [e setSamplerStates:smps withRange:NSMakeRange(0, 16)];
            [e setBytes:scale length:84 * sizeof(float) atIndex:2];
        };
        gp.ringInN = 0;
        [e setComputePipelineState:esPipe];
        [e setBuffer:vtxBuf offset:vtxOff atIndex:0];
        [e setBuffer:uboVs offset:uboThis atIndex:1];
        [e setBuffer:vbo offset:(hasInst ? instThis : 0) atIndex:3];
        [e setBytes:&gp length:sizeof(gp) atIndex:4];
        [e setBuffer:geoRing1 offset:0 atIndex:5];
        bindTextures(*in, vtexs, vtexScale, 18u);
        [e dispatchThreads:MTLSizeMake(gp.vertices, inst, 1)
            threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(64, esPipe.maxTotalThreadsPerThreadgroup), 1, 1)];
        gp.ringInN = uint32_t(esBytes / 4u);
        [e setComputePipelineState:gsPipe];
        [e setBuffer:ibo offset:iboThis atIndex:0];
        [e setBuffer:uboVs offset:uboGeo atIndex:1];
        [e setBuffer:geoRing1 offset:0 atIndex:3];
        [e setBytes:&gp length:sizeof(gp) atIndex:4];
        [e setBuffer:geoRing2 offset:0 atIndex:5];
        [e setBuffer:geoList offset:0 atIndex:6];
        bindTextures(*gs, gtexs, gtexScale, 36u);
        [e dispatchThreads:MTLSizeMake(geoPart, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(64, gsPipe.maxTotalThreadsPerThreadgroup), 1, 1)];
        [e endEncoding];
        gp.ringInN = geoPart * gp.maxVerts * gp.vertItem; // what the copy program reads
    }
    if (so && geo) {
        // Stream-out from a geometry program: the copy program is run for every vertex of every finished point, line
        // or triangle, in order (strips come out as separate primitives). The list is made whole on the CPU.
        Flush(2);
        const uint32_t* list = static_cast<const uint32_t*>(geoList.contents);
        const size_t entries = size_t(geoPart) * gp.maxVerts;
        soList.clear();
        for (size_t i = 0; i < entries; i++)
            if (list[i * gp.perOut] != kGeometryNone) soList.insert(soList.end(), list + i * gp.perOut, list + (i + 1u) * gp.perOut);
        StreamOutResult& out = *s.streamOut;
        out.count = uint32_t(soList.size());
        out.perPrim = gp.perOut;
        out.dwordMask = vs->soDwordMask;
        out.nextPrim = geoLeft ? s.geoFirstPrim + geoPart : 0u;
        if (!out.count) { drawsExecuted++; return true; }
        const size_t bytes = soList.size() * 32u * sizeof(uint32_t);
        if (!soRecords || soRecords.length < bytes)
            soRecords = [dev newBufferWithLength:std::max<size_t>(bytes, 256u << 10) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vids = [dev newBufferWithBytes:soList.data() length:soList.size() * 4u options:MTLResourceStorageModeShared];
        id<MTLComputeCommandEncoder> e = soRecords && vids ? [Batch() computeCommandEncoder] : nil;
        if (!e) return false;
        [e setComputePipelineState:soPipe];
        [e setBuffer:vids offset:0 atIndex:0];
        [e setBuffer:uboVs offset:uboThis atIndex:1];
        [e setBuffer:soRecords offset:0 atIndex:3];
        [e setBytes:&gp length:sizeof(gp) atIndex:4];
        [e setBuffer:geoRing2 offset:0 atIndex:5];
        [e dispatchThreads:MTLSizeMake(out.count, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(64, soPipe.maxTotalThreadsPerThreadgroup), 1, 1)];
        [e endEncoding];
        id<MTLCommandBuffer> commands = Batch();
        Flush(2);
        if (commands.status == MTLCommandBufferStatusError) return false;
        out.dwords = {static_cast<const uint32_t*>(soRecords.contents), soList.size() * 32u};
        drawsExecuted++;
        return true;
    }
    if (so) {
        if (useIbo || s.primType != 1u) {
            static uint32_t s_warn = 0;
            if (s_warn++ < 4) std::printf("[MTL3D] stream-out draw not modelled: prim=%u indexed=%d\n", s.primType, int(useIbo));
            return false;
        }
        const uint32_t n = std::min<uint32_t>(drawCount, 65536u);
        if (!n) { s.streamOut->count = 0; return true; }
        const size_t bytes = size_t(n) * 32u * sizeof(uint32_t);
        if (!soRecords || soRecords.length < bytes)
            soRecords = [dev newBufferWithLength:std::max<size_t>(bytes, 256u << 10) options:MTLResourceStorageModeShared];
        if (!soRecords) return false;
        // Texture-free kernels only read CPU-filled buffers. Run them on an
        // independent queue without splitting the frame's open render pass.
        if (!soQueue) soQueue = [dev newCommandQueue];
        id<MTLCommandBuffer> soCb = vs->usedTexturesMask ? nil : [soQueue commandBuffer];
        if (!soCb) EndEncoder();
        id<MTLCommandBuffer> commands = soCb ?: Batch();
        id<MTLComputeCommandEncoder> e = [commands computeCommandEncoder];
        if (!e) return false;
        [e setComputePipelineState:soPipe];
        [e setBuffer:vtxBuf offset:vtxOff atIndex:0];
        [e setBuffer:uboVs offset:uboThis atIndex:1];
        [e setBuffer:soRecords offset:0 atIndex:3];
        if (vs->usedTexturesMask) {
            id<MTLSamplerState> vsmps[16];
            for (uint32_t i = 0; i < 16u; i++) vsmps[i] = GuestSampler(*s.regs, 0x3C000u + (18u + i) * 12u);
            [e setTextures:vtexs withRange:NSMakeRange(0, 16)];
            [e setSamplerStates:vsmps withRange:NSMakeRange(0, 16)];
            [e setBytes:vtexScale length:sizeof(vtexScale) atIndex:2];
        }
        [e dispatchThreads:MTLSizeMake(n, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(128, soPipe.maxTotalThreadsPerThreadgroup), 1, 1)];
        [e endEncoding];
        if (soCb) {
            [soCb commit];
            CFTimeInterval w0 = CACurrentMediaTime();
            [soCb waitUntilCompleted];
            { const double w = CACurrentMediaTime() - w0; stWaitSecs += w; o.gpuWaitSecs_ += w; }
            stWaits++;
        } else {
            Flush(2);
        }
        StreamOutResult& out = *s.streamOut;
        out.count = n;
        out.dwordMask = vs->soDwordMask;
        if (commands.status == MTLCommandBufferStatusError) return false;
        const auto* records = static_cast<const uint32_t*>(soRecords.contents);
        out.dwords = {records, size_t(n) * 32u};
        drawsExecuted++;
        return true;
    }
    // 4) Record the draw. Render targets stay GPU-resident: guest RAM is only uploaded on first use / after a
    //    CPU write, and read back in FlushRenderTarget() (scan-out or CPU texture sample).
    //    Consecutive draws to the same target share one render pass.
    // The depth buffer is the one the guest has bound (DB_DEPTH_BASE), whatever the colour target.
    // A draw that neither tests nor writes depth keeps whatever the open pass already has.
    // A depth surface can have several slices (shadow cascades); DB_DEPTH_VIEW picks the one drawn to. The
    // slice number rides in the low byte of the key (the base itself is 256-byte aligned).
    // A draw with the stencil test on uses the buffer too. Whether the buffer has a stencil plane follows
    // the guest's depth format (DB_DEPTH_INFO).
    DepthBuffer* db = wantDb ? GetDepthBuffer(dbBaseNow, rt->width, rt->height, dbStencil) : nullptr;
    id<MTLTexture> wantDepth = db ? db->tex : ((enc && encRt == rt && encDepth) ? encDepth : rt->depth);
    const bool passStencil = wantDepth.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    if (passStencil != (wantDb && dbStencil)) {
        // The pass's depth attachment is not of the kind the pipeline was built for (a draw without depth
        // use riding in a pass that has a stencil plane, or a buffer that could not be made).
        pipe = GetOrCreatePipeline(*vs, *ps, blendOn, blendCtrl, rt->fmtKind, srgb, writeMask, passStencil, true, samples, alphaToMask);
        if (!pipe) return true; // nothing drawn
    }
    const uint64_t locs = samples > 1u ? (uint64_t(RegGet(regs, 0x28C20u)) << 32 | RegGet(regs, 0x28C1Cu)) : 0u;
    if (!enc || encRt != rt || encDepth != wantDepth || encSrgb != srgb || encSamples != samples || encLocs != locs) {
        EndEncoder();
        if (samples > 1u && !PrepareSamples(*rt, wantDepth, samples)) return true; // nothing drawn
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = srgb ? rt->srgbColor : rt->color;
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = wantDepth;
        rp.depthAttachment.loadAction = MTLLoadActionLoad;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        if (passStencil) {
            rp.stencilAttachment.texture = wantDepth;
            rp.stencilAttachment.loadAction = MTLLoadActionLoad;
            rp.stencilAttachment.storeAction = MTLStoreActionStore;
        }
        if (samples > 1u) {
            // Drawn into the samples, which are averaged into the plain texture when the pass ends; of the depth the
            // first sample is kept there.
            id<MTLTexture> msDepth = msDepths[(__bridge const void*)wantDepth].tex;
            auto resolve = [](MTLRenderPassAttachmentDescriptor* at, id<MTLTexture> ms) {
                at.resolveTexture = at.texture;
                at.texture = ms;
                at.storeAction = MTLStoreActionStoreAndMultisampleResolve;
            };
            resolve(rp.colorAttachments[0], srgb ? [rt->msColor newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB] : rt->msColor);
            resolve(rp.depthAttachment, msDepth);
            rp.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterSample0;
            if (passStencil) {
                resolve(rp.stencilAttachment, msDepth);
                rp.stencilAttachment.stencilResolveFilter = MTLMultisampleStencilResolveFilterSample0;
            }
            // PA_SC_AA_SAMPLE_LOCS: for each sample x and y from the pixel's middle, four bits with sign, in
            // sixteenths. Left at 0 they would all be the middle: taken as not set, and the host's own are used.
            if (locs && (1u << aaLog) == samples) {
                MTLSamplePosition at[8];
                for (uint32_t i = 0; i < samples; i++) {
                    auto off = [&](uint32_t n) { const int v = int((locs >> (n * 4u)) & 0xFu); return 0.5f + float(v >= 8 ? v - 16 : v) / 16.0f; };
                    at[i] = MTLSamplePositionMake(off(i * 2u), off(i * 2u + 1u));
                }
                [rp setSamplePositions:at count:samples];
            }
        }
        enc = [Batch() renderCommandEncoderWithDescriptor:rp];
        encSrgb = srgb;
        encSamples = samples;
        encLocs = locs;
        encDepth = wantDepth;
        stPasses++;
        {
            static const bool s_stats = debug::Value("gpu.stats") != nullptr;
            static std::unordered_map<uint64_t, uint32_t> s_seen;
            if (s_stats) {
                uint32_t& n = s_seen[RtKey(rt->cb0Base, rt->width, rt->height)];
                if (++n == 400) std::printf("[MTL3D-PASS] target %08x %ux%u fmtKind=%u reached 400 passes\n", rt->cb0Base, rt->width, rt->height, rt->fmtKind);
            }
        }
        encRt = rt;
    }
    [enc setRenderPipelineState:pipe];
    static const bool s_dbgNoDepth = debug::Value("gpu.nodepth") != nullptr; // debugging aid
    const uint32_t dbgFlags = (__builtin_expect(g_dbgFlags != 0u, 0) && (g_dbgFlagsBase == 0u || g_dbgFlagsBase == s.cb0Base)) ? g_dbgFlags : 0u;
    uint32_t depthCtl = (s_dbgNoDepth || (dbgFlags & 1u)) ? 0u : s.dbDepthCtrl;
    if (__builtin_expect(g_dbgZEqual != 2u, 0) && ((depthCtl >> 4) & 7u) == 2u) depthCtl = (depthCtl & ~0x70u) | (g_dbgZEqual << 4);
    // Stencil: only with the guest's own buffer bound and a format that has the plane. The reference
    // values are the low bytes of DB_STENCILREFMASK (front faces) and DB_STENCILREFMASK_BF (back faces,
    // when DB_DEPTH_CONTROL bit 7 gives them their own settings).
    const bool stencilOn = passStencil && db != nullptr && (depthCtl & 1u) != 0u;
    const uint32_t refFront = RegGet(regs, 0x28430u), refBack = RegGet(regs, 0x28434u);
    [enc setDepthStencilState:DepthState(depthCtl, stencilOn, refFront, refBack)];
    if (stencilOn) {
        [enc setStencilFrontReferenceValue:(refFront & 0xFFu) backReferenceValue:(((depthCtl & 0x80u) ? refBack : refFront) & 0xFFu)];
        if (FirstUse(4, (depthCtl & 0x80u) ? 1u : 0u))
            std::printf("[MTL3D-FEATURE] stencil test%s: DB_DEPTH_CONTROL %08x, DB_STENCILREFMASK %08x / %08x, depth buffer %08x\n",
                        (depthCtl & 0x80u) ? " (two-sided)" : "", depthCtl, refFront, refBack, dbBaseNow);
    } else if ((depthCtl & 1u) != 0u && FirstUse(4, 3u)) {
        std::printf("[MTL3D-FEATURE] stencil test asked for without a stencil plane (DB_DEPTH_CONTROL %08x, DB_DEPTH_INFO %08x, depth base %08x): off\n",
                    depthCtl, RegGet(regs, 0x28010u), dbBaseNow);
    }
    // The constant blend colour (CB_BLEND_RED, GREEN, BLUE, ALPHA), for the factors that use it.
    if (blendOn)
        [enc setBlendColorRed:BitsToF32(RegGet(regs, 0x28414u)) green:BitsToF32(RegGet(regs, 0x28418u))
                         blue:BitsToF32(RegGet(regs, 0x2841Cu)) alpha:BitsToF32(RegGet(regs, 0x28420u))];

    // Real R700 Viewport (PA_CL_VPORT_XSCALE..ZOFFSET = 0x2843C..0x28450)
    MTLViewport vp;
    float vpSX = BitsToF32(RegGet(regs, 0x2843Cu));
    float vpOX = BitsToF32(RegGet(regs, 0x28440u));
    float vpSY = BitsToF32(RegGet(regs, 0x28444u));
    float vpOY = BitsToF32(RegGet(regs, 0x28448u));
    float vpW = 2.0f * std::fabs(vpSX);
    float vpH = 2.0f * std::fabs(vpSY);
    if (!screenSpace && vpW >= 1.0f && vpH >= 1.0f && vpW <= 4096.0f && vpH <= 4096.0f) {
        vp.originX = vpOX - std::fabs(vpSX);
        vp.originY = vpOY - std::fabs(vpSY);
        vp.width = vpW;
        vp.height = vpH;
    } else {
        vp.originX = 0.0; vp.originY = 0.0;
        vp.width = double(s.cb0Width);
        vp.height = double(s.cb0Height);
    }
    vp.znear = 0.0; vp.zfar = 1.0;
    [enc setViewport:vp];

    // Face culling (PA_SU_SC_MODE_CNTL 0x28814): bit 0 culls front faces, bit 1 back faces, bit 2 says
    // which winding is the front: clear = counter-clockwise as seen on screen, set = clockwise.
    // (Checked against the Wii U Menu: the other reading culls its whole scene.) The viewport above
    // always draws y-up-is-top, so a positive guest Y scale (y-up-is-bottom) reverses what is seen.
    {
        const uint32_t su = RegGet(regs, 0x28814u);
        bool frontCw = (su & 4u) != 0u;
        // (A positive viewport Y scale is handled by flipping in the vertex shader, so the picture here is
        // the chip's and the winding needs no correction.)
        // Rectangle lists are left unculled: their expansion here does not keep a defined winding.
        static const bool s_dbgNoCull = debug::Value("gpu.nocull") != nullptr; // debugging aid
        const uint32_t cull = ((s.primType == 0x11u && !geo) || s_dbgNoCull || (dbgFlags & 2u)) ? 0u : (su & 3u);
        [enc setFrontFacingWinding:frontCw ? MTLWindingClockwise : MTLWindingCounterClockwise];
        [enc setCullMode:cull == 1u ? MTLCullModeFront : cull == 2u ? MTLCullModeBack : MTLCullModeNone];
        // Polygon offset: PA_SU_SC_MODE_CNTL bit 11 enables it for front faces, bit 12 for back faces;
        // PA_SU_POLY_OFFSET_FRONT/BACK_SCALE (0x28E00 / 0x28E08) hold the slope factor times 16 and
        // ..._OFFSET (0x28E04 / 0x28E0C) the constant term in depth-buffer units. The host has one setting
        // for both faces, so the front pair is used when front faces have it, else the back pair.
        if (su & 0x1800u) {
            const uint32_t r = (su & 0x800u) ? 0x28E00u : 0x28E08u;
            [enc setDepthBias:BitsToF32(RegGet(regs, r + 4u)) slopeScale:BitsToF32(RegGet(regs, r)) / 16.0f clamp:0.0f];
        } else {
            [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        }
        if (cull == 3u && (geo ? gp.perOut == 3u : TrianglePrimitive(s.primType))) {
            tmMark(4);
            return true; // both faces culled: no triangle is drawn
        }
    }

    // Real R700 Scissor (PA_SC_GENERIC_SCISSOR 0x28240/0x28244 & PA_SC_VPORT_SCISSOR_0 0x28250/0x28254)
    // Bounded by the surface drawn to (for a depth-only draw that is the depth surface, not the colour one).
    int32_t scL = 0, scT = 0, scR = int32_t(depthOnlyW ? rt->width : s.cb0Width), scB = int32_t(depthOnlyW ? rt->height : s.cb0Height);
    auto intersectScissor = [&](uint32_t tlReg, uint32_t brReg) {
        uint32_t tl = RegGet(regs, tlReg);
        uint32_t br = RegGet(regs, brReg);
        if (tl == 0 && br == 0) return;
        int32_t l = int32_t(tl & 0x3FFFu), t = int32_t((tl >> 16) & 0x3FFFu);
        int32_t r = int32_t(br & 0x3FFFu), b = int32_t((br >> 16) & 0x3FFFu);
        if (r > l && b > t) {
            scL = std::max(scL, l); scT = std::max(scT, t);
            scR = std::min(scR, r); scB = std::min(scB, b);
        }
    };
    intersectScissor(0x28240u, 0x28244u);
    intersectScissor(0x28250u, 0x28254u);
    if (scR <= scL || scB <= scT || (dbgFlags & 4u)) { scL = 0; scT = 0; scR = int32_t(rt->width); scB = int32_t(rt->height); }
    [enc setScissorRect:(MTLScissorRect){NSUInteger(scL), NSUInteger(scT), NSUInteger(scR - scL), NSUInteger(scB - scT)}];

    if (geo) {
        [enc setVertexBytes:&gp length:sizeof(gp) atIndex:4];
        [enc setVertexBuffer:geoRing2 offset:0 atIndex:5];
    } else if (nAttribs > 0) [enc setVertexBuffer:vtxBuf offset:vtxOff atIndex:0];
    if (hasInst && !geo) [enc setVertexBuffer:vbo offset:instThis atIndex:kInstanceBufferIndex];
    [enc setVertexBuffer:uboVs offset:uboThis atIndex:1];
    [enc setFragmentBuffer:uboPs offset:uboThis atIndex:0];
    if (vs->usedTexturesMask) {
        id<MTLSamplerState> vsmps[16];
        for (uint32_t i = 0; i < 16u; i++) vsmps[i] = GuestSampler(*s.regs, 0x3C000u + (18u + i) * 12u);
        [enc setVertexTextures:vtexs withRange:NSMakeRange(0, 16)];
        [enc setVertexSamplerStates:vsmps withRange:NSMakeRange(0, 16)];
        [enc setVertexBytes:vtexScale length:sizeof(vtexScale) atIndex:2];
    }
    [enc setFragmentTextures:texs withRange:NSMakeRange(0, 16)];
    [enc setFragmentBytes:texScale length:sizeof(texScale) atIndex:2];
    [enc setFragmentTextures:cubes withRange:NSMakeRange(16, 16)];
    [enc setFragmentTextures:arrs withRange:NSMakeRange(32, 16)];
    {
        id<MTLSamplerState> smps[16];
        for (uint32_t i = 0; i < 16u; i++) smps[i] = GuestSampler(*s.regs, 0x3C000u + i * 12u);
        smps[15] = atlasSampler; // reserved for cube maps and slice atlases
        [enc setFragmentSamplerStates:smps withRange:NSMakeRange(0, 16)];
    }
    const MTLPrimitiveType prim = MapPrimitive(s.primType);
    const uint32_t instances = std::min<uint32_t>(std::max<uint32_t>(s.numInstances, 1u), 16384u);
    if (geo) {
        [enc drawIndexedPrimitives:(gp.perOut == 1u ? MTLPrimitiveTypePoint : gp.perOut == 2u ? MTLPrimitiveTypeLine : MTLPrimitiveTypeTriangle)
                        indexCount:NSUInteger(geoPart) * gp.maxVerts * gp.perOut indexType:MTLIndexTypeUInt32 indexBuffer:geoList indexBufferOffset:0];
    } else if (useIbo) {
        [enc drawIndexedPrimitives:prim indexCount:drawCount indexType:MTLIndexTypeUInt32 indexBuffer:ibo indexBufferOffset:iboThis
                     instanceCount:instances];
    } else {
        [enc drawPrimitives:prim vertexStart:0 vertexCount:drawCount instanceCount:instances];
    }

    if ((s.dbDepthCtrl & 0x4u) || stencilOn) { // depth or stencil write
        if (db) db->seq++; else rt->depthSeq++;
        if (samples == 1u && !msDepths.empty())
            if (auto it = msDepths.find((__bridge const void*)wantDepth); it != msDepths.end()) it->second.fresh = false;
    }
    rt->dirtyGpu = true;
    rt->writeSeq = ++writeSeq;
    if (samples > 1u) rt->msSeq = writeSeq;
    if (IntegerTarget(rt->fmtKind)) {
        // Unsigned-integer target (GPU texture compression): the result belongs in guest memory in the chip's
        // tiled layout, so that the texture unit (and the CPU) read real BC blocks from there.
        // Nothing can read those bytes before a later draw samples them or the guest is told the work is
        // done, so the copy is queued and made at that point (ResolveIntWrites), one GPU wait for all.
        const uint32_t eb = RtTexelBytes(rt->fmtKind);
        const uint32_t tm = s.cb0TileMode;
        const uint32_t hAlign = (tm >= 4u) ? 16u : (tm >= 2u) ? 8u : 1u;
        const uint32_t sliceBytes = pitch * ((s.cb0Height + hAlign - 1u) / hAlign * hAlign) * eb;
        IntWrite iw;
        iw.color = rt->color;
        iw.fmtKind = rt->fmtKind; iw.width = rt->width; iw.height = rt->height; iw.pitch = pitch; iw.tileMode = tm;
        iw.base = ((tm >= 4u) ? (s.cb0Base & ~0x7FFu) : s.cb0Base) + sliceBytes * s.cb0Slice;
        // 2D macro-tiled slices rotate the pipe/bank swizzle by 2 per slice (same rule as the cube-map reader).
        iw.swizzle = (tm >= 4u) ? ((((s.cb0Base >> 8) & 7u) + 2u * s.cb0Slice) & 7u) : 0u;
        iw.span = ((pitch + 31u) & ~31u) * ((s.cb0Height + 31u) & ~31u) * eb;
        intWrites.push_back(iw);
        intKick = true;
        intLo = std::min(intLo, iw.base);
        intHi = std::max<uint64_t>(intHi, uint64_t(iw.base) + iw.span);
        static uint32_t s_intLog = 0;
        if (s_intLog++ < 12)
            std::printf("[MTL3D-INT] draw=%llu cb0=%08x %ux%u fmt=%u tile=%u slice=%u -> guest %08x (%u bytes/texel)\n",
                        (unsigned long long)drawsExecuted, s.cb0Base, rt->width, rt->height, s.cb0Format, tm, s.cb0Slice, iw.base, eb);
    }
    if (drawsExecuted < 8) {
        std::printf("[MTL3D-DRAW #%llu] cb0=0x%08x %ux%u vtx=%u prim=%u\n",
                    (unsigned long long)drawsExecuted, s.cb0Base, s.cb0Width, s.cb0Height, s.vtxCount, s.primType);
    }
    if (__builtin_expect(DumpActive(drawsExecuted), 0)) { // with gpu.dump: also write this draw's render target after the draw
        Flush(7);
        std::vector<uint8_t> px;
        ReadColor(*rt, px);
        char path[1024];
        std::snprintf(path, sizeof path, "%s/vkdump/draw%04llu.ppm", DebugDir().c_str(), (unsigned long long)drawsExecuted);
        WritePpm(path, *rt, px);
        if (rt->fmtKind != 1u) { // alpha plane
            std::snprintf(path, sizeof path, "%s/vkdump/draw%04llu.a.pgm", DebugDir().c_str(), (unsigned long long)drawsExecuted);
            if (FILE* f = std::fopen(path, "wb")) {
                std::fprintf(f, "P5\n%u %u\n255\n", rt->width, rt->height);
                for (size_t i = 3; i < px.size(); i += 4) std::fputc(px[i], f);
                std::fclose(f);
            }
        }
        if (rt->fmtKind == 1u) { // float values on a 6x6 grid
            std::snprintf(path, sizeof path, "%s/vkdump/draw%04llu.hdr.txt", DebugDir().c_str(), (unsigned long long)drawsExecuted);
            if (FILE* f = std::fopen(path, "w")) {
                for (uint32_t gy = 0; gy < 6; gy++) {
                    for (uint32_t gx = 0; gx < 6; gx++) {
                        uint32_t x = (rt->width * (2u * gx + 1u)) / 12u, y = (rt->height * (2u * gy + 1u)) / 12u;
                        uint16_t q[4]; std::memcpy(q, px.data() + (size_t(y) * rt->width + x) * 8u, 8);
                        std::fprintf(f, "(%.3f %.3f %.3f %.3f) ", HalfToF32(q[0]), HalfToF32(q[1]), HalfToF32(q[2]), HalfToF32(q[3]));
                    }
                    std::fprintf(f, "\n");
                }
                std::fclose(f);
            }
        }
    }
    tmMark(5);
    if (s_tm && (++s_tmN % 5000u) == 0) {
        mach_timebase_info_data_t tbi; mach_timebase_info(&tbi);
        auto us = [&](uint64_t t) { return double(t) * double(tbi.numer) / double(tbi.denom) / 1e3 / 5000.0; };
        std::printf("[MTL3D-TIME] us/draw: shaders+pipeline %.1f textures %.1f uniforms %.1f indices %.1f vertices %.1f encode %.1f\n",
                    us(s_tmAcc[0]), us(s_tmAcc[1]), us(s_tmAcc[2]), us(s_tmAcc[3]), us(s_tmAcc[4]), us(s_tmAcc[5]));
        for (auto& a : s_tmAcc) a = 0;
    }
    drawsExecuted++;
    // Multiple render targets: replay the draw once per additional color target the pixel shader exports to,
    // each with a shader variant that routes that export to the single attachment.
    if (s.psColorExport == 0u) {
        o.extraTargets_.clear();
        uint32_t targetMask = (((s.cbColorCtrl >> 4) & 7u) == 1u) ? 0u : RegGet(regs, 0x28238u);
        for (uint32_t n = 1; n < 8u && (ps->colorExportMask >> n) != 0u; n++) {
            if (!((ps->colorExportMask >> n) & 1u) || !((targetMask >> (n * 4u)) & 0xFu)) continue;
            uint32_t base = RegGet(regs, 0x28040u + n * 4u) << 8;
            uint32_t size = RegGet(regs, 0x28060u + n * 4u);
            uint32_t info = RegGet(regs, 0x280A0u + n * 4u);
            if (base == 0u || ((info >> 2) & 0x3Fu) == 0u) continue;
            R700DrawState t = s;
            t.cb0Base = base;
            t.cb0Pitch = ((size & 0x3FFu) + 1u) * 8u;
            t.cb0Width = (t.cb0Pitch == 864u) ? 854u : t.cb0Pitch;
            t.cb0Height = (((size >> 10) & 0xFFFFFu) + 1u) * 64u / t.cb0Pitch;
            t.cb0Format = (info >> 2) & 0x3Fu;
            t.cb0TileMode = (info >> 8) & 0xFu;
            t.cb0Slice = RegGet(regs, 0x28080u + n * 4u) & 0x7FFu;
            t.psColorExport = n;
            if (ExecuteDraw(bus, t)) o.extraTargets_.push_back(base);
        }
        if (geoLeft) { // the rest of a geometry draw done in parts (each part repeats itself for the further targets above)
            R700DrawState t = s;
            t.geoFirstPrim = s.geoFirstPrim + geoPart;
            ExecuteDraw(bus, t);
        }
    }
    return true;
}

} // namespace host
