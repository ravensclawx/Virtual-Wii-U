// Shader modules, graphics pipelines and the pipeline cache on disk (from pipelines.mm at macos-final).
#include "host/gpu/vk_renderer_impl.h"
#include "host/osd.h"
#include <filesystem>
#include <fstream>
#include <thread>

namespace host {

// The pipeline cache lives in the user's cache folder: Linux $XDG_CACHE_HOME (or ~/.cache), Windows %LOCALAPPDATA%.
void Renderer::Impl::LoadPipelineCache() {
    std::vector<char> data;
    if (debug::Value("gpu.shader.salt") == nullptr) {
        const std::filesystem::path dir = vk::CacheDir();
        if (!dir.empty()) {
            pipelineCachePath = (dir / "pipelines_v1.bin").string();
            std::ifstream f(pipelineCachePath, std::ios::binary);
            if (f) data.assign(std::istreambuf_iterator<char>(f), {});
        }
    }
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();
    ci.pInitialData = data.empty() ? nullptr : data.data();
    // The driver checks the header (vendor, device, driver version) and ignores data from another one.
    if (vkCreatePipelineCache(dev, &ci, nullptr, &pipelineCache) != VK_SUCCESS) {
        ci.initialDataSize = 0;
        ci.pInitialData = nullptr;
        vkCreatePipelineCache(dev, &ci, nullptr, &pipelineCache);
    }
}

void Renderer::Impl::SavePipelineCache() {
    if (!pipelineCache || pipelineCachePath.empty()) return;
    size_t size = 0;
    if (vkGetPipelineCacheData(dev, pipelineCache, &size, nullptr) != VK_SUCCESS || !size) return;
    std::vector<char> data(size);
    if (vkGetPipelineCacheData(dev, pipelineCache, &size, data.data()) != VK_SUCCESS) return;
    const std::string tmp = pipelineCachePath + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f.write(data.data(), std::streamsize(size));
        if (!f) return;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, pipelineCachePath, ec);
    if (ec) std::filesystem::remove(tmp, ec);
}

// CB_BLENDn_CONTROL blend factors. 13, 14, 19 and 20 take the constant colour of CB_BLEND_RED..ALPHA
// (0x28414..0x28420), which the draw hands to the host as its blend constants.
static VkBlendFactor MapBlendFactor(uint32_t f) {
    switch (f & 0x1Fu) {
    case 0:  return VK_BLEND_FACTOR_ZERO;
    case 1:  return VK_BLEND_FACTOR_ONE;
    case 2:  return VK_BLEND_FACTOR_SRC_COLOR;
    case 3:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 4:  return VK_BLEND_FACTOR_SRC_ALPHA;
    case 5:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 6:  return VK_BLEND_FACTOR_DST_ALPHA;
    case 7:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 8:  return VK_BLEND_FACTOR_DST_COLOR;
    case 9:  return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    // 11 BOTH_SRC_ALPHA, 12 BOTH_INV_SRC_ALPHA. ASSUMPTION: taken as source alpha and its complement for
    // the factor they are written in (their old meaning also sets the other factor); not seen in use.
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 12: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 13: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 14: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 19: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 20: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    // The pixel shader's second colour output (export 1): the program is then translated with one.
    case 15: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 16: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 17: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 18: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    default:
        if (FirstUse(3, 32u + (f & 0x1Fu)))
            std::printf("[VKR] blend factor %u is not known: taken as ONE\n", f & 0x1Fu);
        return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp MapBlendOp(uint32_t op) {
    switch (op & 7u) {
    case 0: return VK_BLEND_OP_ADD;
    case 1: return VK_BLEND_OP_SUBTRACT;
    case 2: return VK_BLEND_OP_MIN;
    case 3: return VK_BLEND_OP_MAX;
    case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default: return VK_BLEND_OP_ADD;
    }
}

// ROP3 whose result does not depend on the pattern: its low four bits are the truth table of source and
// destination (bit (src << 1 | dst)). The host's logic operations, in that order.
static VkLogicOp MapLogicOp(uint32_t rop) {
    static constexpr VkLogicOp kOps[16] = {
        VK_LOGIC_OP_CLEAR, VK_LOGIC_OP_NOR, VK_LOGIC_OP_AND_INVERTED, VK_LOGIC_OP_COPY_INVERTED,
        VK_LOGIC_OP_AND_REVERSE, VK_LOGIC_OP_INVERT, VK_LOGIC_OP_XOR, VK_LOGIC_OP_NAND,
        VK_LOGIC_OP_AND, VK_LOGIC_OP_EQUIVALENT, VK_LOGIC_OP_NO_OP, VK_LOGIC_OP_OR_INVERTED,
        VK_LOGIC_OP_COPY, VK_LOGIC_OP_OR_REVERSE, VK_LOGIC_OP_OR, VK_LOGIC_OP_SET,
    };
    return kOps[rop & 0xFu];
}

static VkShaderModule CompileModule(VkDevice dev, const CompiledShader& cs) {
    const bool isVs = cs.stage == ShaderStage::Vertex, isCs = cs.stage == ShaderStage::Compute;
    const double t0 = Seconds();
    // Testing: gpu.shader.salt=text makes every source new to the pipeline cache (as on a first run).
    static const char* s_salt = debug::Value("gpu.shader.salt");
    std::string err;
    const auto spirv = vk::CompileGlsl(isCs ? VK_SHADER_STAGE_COMPUTE_BIT : isVs ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT,
                                       s_salt ? cs.source + "// " + s_salt + "\n" : cs.source, isCs ? "cs" : isVs ? "vs" : "ps", &err);
    static const bool s_hitch = debug::Value("hitch") != nullptr;
    if (s_hitch) std::printf("[HITCH] %s shader compile %.1f ms\n", isCs ? "compute" : isVs ? "vertex" : "pixel", (Seconds() - t0) * 1e3);
    if (spirv.empty()) {
        static std::atomic<uint32_t> s_errLog = 0;
        if (s_errLog++ < 12) {
            std::fprintf(stderr, "[R700-SHADER] GLSL compile error (%s): %s\n", isCs ? "CS" : isVs ? "VS" : "PS", err.c_str());
            // The source, to find the line the message names.
            static const bool s_dumpSrc = debug::Value("gpu.shader.errsrc") != nullptr;
            if (s_dumpSrc) std::fprintf(stderr, "%s\n", cs.source.c_str());
        }
        return VK_NULL_HANDLE;
    }
    return vk::MakeShader(dev, spirv);
}

VkShaderModule Renderer::Impl::Module(const CompiledShader& cs) {
    if (auto it = modules.find(&cs); it != modules.end()) return it->second;
    auto same = sourceModules.find(cs.source);
    if (same == sourceModules.end()) same = sourceModules.emplace(cs.source, CompileModule(dev, cs)).first;
    modules.emplace(&cs, same->second);
    return same->second;
}

// The geometry stage's first two programs and stream-out's (shader.h): the draws' descriptor set and push constants.
VkPipeline Renderer::Impl::GetOrCreateComputePipeline(const CompiledShader& cs) {
    if (auto it = computePipes.find(&cs); it != computePipes.end()) return it->second;
    SlowWork slow(*this);
    VkPipeline pipe = VK_NULL_HANDLE;
    if (VkShaderModule m = cs.stage == ShaderStage::Compute ? Module(cs) : VK_NULL_HANDLE) {
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = m;
        ci.stage.pName = "main";
        ci.layout = pipeLayout;
        if (vkCreateComputePipelines(dev, pipelineCache, 1, &ci, nullptr, &pipe) != VK_SUCCESS) {
            pipe = VK_NULL_HANDLE;
            std::fprintf(stderr, "[VKR] compute pipeline error\n");
        }
    }
    computePipes.emplace(&cs, pipe);
    return pipe;
}

VkPipeline Renderer::Impl::GetOrCreatePipeline(const CompiledShader& vs, const CompiledShader& ps, bool blendOn, uint32_t blendCtrl, uint32_t fmtKind,
                                               bool srgb, uint32_t targetMask, bool stencilFormat, VkPrimitiveTopology topology, uint32_t rop,
                                               bool noYield, uint32_t samples, bool alphaToMask) {
    // A blend word of 0 with blending on is ZERO/ZERO (writes zeros): the Mii face textures clear their alpha this way.
    const bool logicOp = rop != 0u && haveLogicOp && fmtKind == 0u && !srgb;
    const bool blendEn = blendOn && !IntegerTarget(fmtKind) && !logicOp; // integer targets do not blend
    const uint64_t blendKey = blendEn ? (1ull | (uint64_t(blendCtrl) << 1)) : 0ull; // bit 0 keeps 'on, word 0' distinct from 'off'
    const uint64_t key = reinterpret_cast<uintptr_t>(&vs) ^ (reinterpret_cast<uintptr_t>(&ps) * 1315423911ull) ^
                         (blendKey * 2654435761ull) ^ (uint64_t(fmtKind + (srgb ? 8u : 0u)) * 0x9E3779B97F4A7C15ull) ^
                         (uint64_t(targetMask ^ 0xFu) * 0xC2B2AE3D27D4EB4Full) ^ (stencilFormat ? 0x94D049BB133111EBull : 0ull) ^
                         (uint64_t(topology + 1u) * 0xD6E8FEB86659FD93ull) ^ (uint64_t(logicOp ? (0x100u | (rop & 0xFu)) : 0u) * 0xA0761D6478BD642Full) ^
                         ((uint64_t(samples - 1u) * 2u + (alphaToMask ? 1u : 0u)) * 0xE7037ED1A0B428DBull);
    if (auto it = pipeCache.find(key); it != pipeCache.end()) return it->second;

    SlowWork slow(*this, !noYield);
    VkShaderModule vm = VK_NULL_HANDLE, pm = VK_NULL_HANDLE;
    const bool vsKnown = modules.count(&vs) || sourceModules.count(vs.source);
    const bool psKnown = modules.count(&ps) || sourceModules.count(ps.source);
    if (!vsKnown && !psKnown) {
        // Both new: compiled side by side. Joined before either cache entry is published.
        std::thread t([&] { pm = CompileModule(dev, ps); });
        vm = CompileModule(dev, vs);
        t.join();
        auto put = [&](const CompiledShader& cs, VkShaderModule m) {
            auto same = sourceModules.emplace(cs.source, m);
            if (!same.second && m) vkDestroyShaderModule(dev, m, nullptr); // the two sources were the same
            modules.emplace(&cs, same.first->second);
            return same.first->second;
        };
        vm = put(vs, vm);
        pm = put(ps, pm);
    } else {
        vm = Module(vs);
        pm = Module(ps);
    }
    VkPipeline pipe = VK_NULL_HANDLE;
    if (vm && pm) {
        VkPipelineShaderStageCreateInfo st[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vm; st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = pm; st[1].pName = "main";

        // Vertex buffer 0: interleaved vec4 per attribute (packed on the CPU from the guest formats); buffer 1 the
        // per-instance attributes, the same record layout, one record per instance.
        const uint32_t nAttribs = uint32_t(std::min<size_t>(vs.attribs.size(), 16u));
        VkVertexInputAttributeDescription attrs[16];
        VkVertexInputBindingDescription binds[2];
        uint32_t nBinds = 0;
        bool anyInst = false;
        for (uint32_t i = 0; i < nAttribs; i++) {
            attrs[i] = {i, vs.attribs[i].perInstance ? 1u : 0u, VK_FORMAT_R32G32B32A32_SFLOAT, i * 16u};
            anyInst |= vs.attribs[i].perInstance;
        }
        if (nAttribs) {
            binds[nBinds++] = {0, nAttribs * 16u, VK_VERTEX_INPUT_RATE_VERTEX};
            if (anyInst) binds[nBinds++] = {1, nAttribs * 16u, VK_VERTEX_INPUT_RATE_INSTANCE};
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vi.vertexBindingDescriptionCount = nBinds;
        vi.pVertexBindingDescriptions = binds;
        vi.vertexAttributeDescriptionCount = nAttribs;
        vi.pVertexAttributeDescriptions = attrs;

        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = topology;
        // Strips are cut by the all-ones index (see the index buffer in ExecuteDraw).
        ia.primitiveRestartEnable = topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VkSampleCountFlagBits(samples);
        ms.alphaToCoverageEnable = alphaToMask ? VK_TRUE : VK_FALSE; // DB_ALPHA_TO_MASK
        // The sample positions are set with every multisampled draw (vk_draw.cpp).
        VkPipelineSampleLocationsStateCreateInfoEXT sl{VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT};
        sl.sampleLocationsEnable = VK_TRUE;
        sl.sampleLocationsInfo.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT; // (the positions themselves are dynamic)
        const bool locs = samples > 1u && haveSampleLocs;
        if (locs) ms.pNext = &sl;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.maxDepthBounds = 1.0f;

        VkPipelineColorBlendAttachmentState ca{};
        ca.blendEnable = blendEn ? VK_TRUE : VK_FALSE;
        ca.srcColorBlendFactor = MapBlendFactor(blendCtrl & 0x1Fu);
        ca.colorBlendOp = MapBlendOp((blendCtrl >> 5) & 7u);
        ca.dstColorBlendFactor = MapBlendFactor((blendCtrl >> 8) & 0x1Fu);
        const bool sepAlpha = ((blendCtrl >> 29) & 1u) != 0;
        ca.srcAlphaBlendFactor = sepAlpha ? MapBlendFactor((blendCtrl >> 16) & 0x1Fu) : ca.srcColorBlendFactor;
        ca.alphaBlendOp = sepAlpha ? MapBlendOp((blendCtrl >> 21) & 7u) : ca.colorBlendOp;
        ca.dstAlphaBlendFactor = sepAlpha ? MapBlendFactor((blendCtrl >> 24) & 0x1Fu) : ca.dstColorBlendFactor;
        // CB_TARGET_MASK for this target: R, G, B, A enables (the host's bits are in the same order).
        ca.colorWriteMask = targetMask & 0xFu;
        if (!haveDualSource) {
            auto second = [](VkBlendFactor f) { return f >= VK_BLEND_FACTOR_SRC1_COLOR && f <= VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; };
            if (second(ca.srcColorBlendFactor) || second(ca.dstColorBlendFactor) || second(ca.srcAlphaBlendFactor) || second(ca.dstAlphaBlendFactor)) {
                if (FirstUse(3, 5u)) std::printf("[VKR] NOT DONE: this GPU has no dual-source blending; drawn without blending\n");
                ca.blendEnable = VK_FALSE;
            }
        }
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.logicOpEnable = logicOp ? VK_TRUE : VK_FALSE;
        cb.logicOp = logicOp ? MapLogicOp(rop) : VK_LOGIC_OP_COPY;
        cb.attachmentCount = 1;
        cb.pAttachments = &ca;

        static constexpr VkDynamicState kDynamic[] = {
            VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
            VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
            VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT, // (last)
        };
        VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dyn.dynamicStateCount = uint32_t(std::size(kDynamic)) - (locs ? 0u : 1u);
        dyn.pDynamicStates = kDynamic;

        // The depth attachment of the pass this pipeline draws in: with or without a stencil plane.
        const VkFormat colour = srgb ? VK_FORMAT_R8G8B8A8_SRGB : RtFormat(fmtKind);
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = 1;
        ri.pColorAttachmentFormats = &colour;
        ri.depthAttachmentFormat = stencilFormat ? depthStencilFormat : VK_FORMAT_D32_SFLOAT;
        ri.stencilAttachmentFormat = stencilFormat ? depthStencilFormat : VK_FORMAT_UNDEFINED;

        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gp.pNext = &ri;
        gp.stageCount = 2;
        gp.pStages = st;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vp;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pDepthStencilState = &ds;
        gp.pColorBlendState = &cb;
        gp.pDynamicState = &dyn;
        gp.layout = pipeLayout;
        // For the on-screen display: was this one in the pipeline cache, or did the driver build it?
        VkPipelineCreationFeedback whole{}, stages[2]{};
        VkPipelineCreationFeedbackCreateInfo feedback{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
        feedback.pPipelineCreationFeedback = &whole;
        feedback.pipelineStageCreationFeedbackCount = 2;
        feedback.pPipelineStageCreationFeedbacks = stages;
        feedback.pNext = gp.pNext;
        gp.pNext = &feedback;
        const double t0 = Seconds();
        const VkResult r = vkCreateGraphicsPipelines(dev, pipelineCache, 1, &gp, nullptr, &pipe);
        // MoltenVK marks the hit on the two stages and not on the whole; other drivers on the whole.
        constexpr VkPipelineCreationFeedbackFlags kHit =
            VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT | VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT;
        const bool cached = (whole.flags & kHit) == kHit || ((stages[0].flags & kHit) == kHit && (stages[1].flags & kHit) == kHit);
        if (r == VK_SUCCESS && !cached) osd::pipelinesBuilt.fetch_add(1, std::memory_order_relaxed);
        static const bool s_hitch = debug::Value("hitch") != nullptr;
        if (s_hitch) std::printf("[HITCH] pipeline build %.1f ms (feedback %x, %.1f ms; stages %x %x)\n", (Seconds() - t0) * 1e3, whole.flags, double(whole.duration) / 1e6, stages[0].flags, stages[1].flags);
        if (r != VK_SUCCESS) {
            pipe = VK_NULL_HANDLE;
            static uint32_t s_errLog = 0;
            if (s_errLog++ < 12) std::fprintf(stderr, "[VKR] pipeline error %d\n", int(r));
        }
    }
    pipeCache.emplace(key, pipe);
    return pipe;
}

} // namespace host
