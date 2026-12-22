// Render targets, depth buffers, render passes, clears, copies and readbacks (from render_targets.mm at macos-final).
#include "host/gpu/vk_renderer_impl.h"

namespace host {

// ---- render passes ---------------------------------------------------------------------------------

void Renderer::Impl::BeginPass(RenderTarget& rt, bool srgb, Image* depth, uint32_t samples, Image* msDepth) {
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    Barrier(cmd);
    const bool ms = samples > 1u && rt.msColor && (!depth || msDepth);
    auto colourView = [&](const Image& img) { return srgb && img.srgbView ? img.srgbView : img.view; };
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = colourView(ms ? *rt.msColor : *rt.color);
    ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (ms) {
        // The samples are averaged into the plain image when the pass ends.
        ca.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
        ca.resolveImageView = colourView(*rt.color);
        ca.resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL;
    }
    VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {rt.width, rt.height}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    if (depth) {
        da.imageView = ms ? msDepth->view : depth->view;
        da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (ms) {
            // Of depth and stencil, sample 0 is what the plain image keeps.
            da.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            da.resolveImageView = depth->view;
            da.resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        ri.pDepthAttachment = &da;
        if (depth->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &da;
        // The render area is the colour target's; a depth buffer smaller than that cannot be attached.
        ri.renderArea.extent.width = std::min(rt.width, depth->width);
        ri.renderArea.extent.height = std::min(rt.height, depth->height);
    }
    vkCmdBeginRendering(cmd, &ri);
    passOpen = true;
    encRt = &rt;
    encSrgb = srgb;
    encDepth = depth;
    encSamples = ms ? samples : 1u;
    encMsDepth = ms ? msDepth : nullptr;
    encPipe = VK_NULL_HANDLE;
    encStateValid = false;
    stPasses++;
}

void Renderer::Impl::EndEncoder() {
    if (!passOpen) return;
    vkCmdEndRendering(batch->cmd);
    passOpen = false;
    encRt = nullptr;
    encDepth = nullptr;
    encSamples = 1;
    encMsDepth = nullptr;
    encPipe = VK_NULL_HANDLE;
    encStateValid = false;
}

void Renderer::Impl::ScaledCopy(const ImageRef& src, uint32_t srcW, uint32_t srcH, const ImageRef& dst, uint32_t dstKind, bool nearest,
                                uint32_t dstW, uint32_t dstH) {
    if (!src || !dst || !srcW || !srcH) return;
    const uint32_t k = (dstKind == 1u || dstKind == 4u) ? dstKind : 0u;
    if (!blitPipe[k]) return;
    stCopies++;
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    Barrier(cmd);
    VkDescriptorSet set = NewSet(blitSetLayout);
    if (!set) return;
    VkDescriptorImageInfo ii{nearest ? nearestSampler : linearSampler, src->Sampled(), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
    const uint32_t w0 = dstW ? std::min(dstW, dst->width) : dst->width, h0 = dstH ? std::min(dstH, dst->height) : dst->height;
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = dst->layerView ? dst->layerView : dst->view;
    ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    ca.loadOp = (w0 == dst->width && h0 == dst->height) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {w0, h0}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, blitPipe[k]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, blitLayout, 0, 1, &set, 0, nullptr);
    const VkViewport vp{0.0f, 0.0f, float(w0), float(h0), 0.0f, 1.0f};
    const VkRect2D sc{{0, 0}, {w0, h0}};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    const float scale[2] = {float(srcW) / float(src->width), float(srcH) / float(src->height)};
    vkCmdPushConstants(cmd, blitLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof scale, scale);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
}

// ---- multisampling ---------------------------------------------------------------------------------
// The guest's multisampled surfaces (PA_SC_AA_CONFIG) are drawn into samples of the host's own, kept beside the
// plain image (RenderTarget::msColor, msDepths) and never in guest memory. They are filled from the plain image
// when they do not hold its contents (anything but a multisampled pass wrote it), drawn into by the pass and
// averaged (colour) or reduced to sample 0 (depth, stencil) into the plain image when the pass ends.
// The guest's sample positions are set with each draw (VK_EXT_sample_locations; without it the host's standard
// ones are used). NOT DONE: the sample mask, and the stencil plane when the samples are filled (set to 0).

namespace {
constexpr const char* kMsFillDepth = R"(#version 450
layout(set = 0, binding = 0) uniform sampler2D src;
void main() { gl_FragDepth = texelFetch(src, ivec2(gl_FragCoord.xy), 0).r; }
)";
constexpr const char* kMsFillColour = R"(#version 450
layout(set = 0, binding = 0) uniform sampler2D src;
layout(location = 0) out vec4 colour;
void main() { colour = texelFetch(src, ivec2(gl_FragCoord.xy), 0); }
)";
constexpr const char* kMsFillVertex = R"(#version 450
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
} // namespace

VkPipeline Renderer::Impl::MsFillPipeline(uint32_t samples, uint32_t kind) {
    const uint32_t key = (samples << 8) | kind;
    if (auto it = msFillPipes.find(key); it != msFillPipes.end()) return it->second;
    VkPipeline& pipe = msFillPipes[key];
    const bool depth = kind >= 0x80u;
    if (!msFillVs) {
        std::string err;
        const auto vs = vk::CompileGlsl(VK_SHADER_STAGE_VERTEX_BIT, kMsFillVertex, "msfill.vert", &err);
        const auto cs = vk::CompileGlsl(VK_SHADER_STAGE_FRAGMENT_BIT, kMsFillColour, "msfill.frag", &err);
        const auto ds = vk::CompileGlsl(VK_SHADER_STAGE_FRAGMENT_BIT, kMsFillDepth, "msfill_depth.frag", &err);
        if (vs.empty() || cs.empty() || ds.empty()) { std::fprintf(stderr, "[VKR] sample fill shader: %s\n", err.c_str()); return pipe; }
        msFillVs = vk::MakeShader(dev, vs);
        msFillColour = vk::MakeShader(dev, cs);
        msFillDepth = vk::MakeShader(dev, ds);
    }
    VkPipelineShaderStageCreateInfo st[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = msFillVs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = depth ? msFillDepth : msFillColour; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo msi{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    msi.rasterizationSamples = VkSampleCountFlagBits(samples);
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.depthTestEnable = dss.depthWriteEnable = depth ? VK_TRUE : VK_FALSE;
    dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    dss.maxDepthBounds = 1.0f;
    VkPipelineColorBlendAttachmentState ca{};
    ca.colorWriteMask = 0xFu;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = depth ? 0u : 1u;
    cb.pAttachments = &ca;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    const VkFormat cf = RtFormat(kind);
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    if (depth) {
        ri.depthAttachmentFormat = kind == 0x81u ? depthStencilFormat : VK_FORMAT_D32_SFLOAT;
        ri.stencilAttachmentFormat = kind == 0x81u ? depthStencilFormat : VK_FORMAT_UNDEFINED;
    } else {
        ri.colorAttachmentCount = 1;
        ri.pColorAttachmentFormats = &cf;
    }
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.pNext = &ri;
    gp.stageCount = 2;
    gp.pStages = st;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &msi;
    gp.pDepthStencilState = &dss;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &ds;
    gp.layout = blitLayout;
    if (vkCreateGraphicsPipelines(dev, pipelineCache, 1, &gp, nullptr, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
    return pipe;
}

// Every sample of `ms` set to its pixel in `src`.
bool Renderer::Impl::FillSamples(const ImageRef& src, const ImageRef& ms, uint32_t kind) {
    const bool depth = (ms->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u;
    const bool stencil = (ms->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u;
    VkPipeline pipe = MsFillPipeline(uint32_t(ms->samples), depth ? (stencil ? 0x81u : 0x80u) : kind);
    if (!pipe) return false;
    VkDescriptorSet set = NewSet(blitSetLayout);
    if (!set) return false;
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    Barrier(cmd);
    VkDescriptorImageInfo ii{nearestSampler, src->Sampled(), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
    const uint32_t fw = std::min(src->width, ms->width), fh = std::min(src->height, ms->height);
    VkRenderingAttachmentInfo at{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    at.imageView = ms->view;
    at.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; // what the source does not cover; the stencil plane to 0
    at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at.clearValue.depthStencil = {1.0f, 0u};
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {ms->width, ms->height}};
    ri.layerCount = 1;
    if (depth) {
        ri.pDepthAttachment = &at;
        if (stencil) ri.pStencilAttachment = &at;
    } else {
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &at;
    }
    vkCmdBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, blitLayout, 0, 1, &set, 0, nullptr);
    const VkViewport vp{0.0f, 0.0f, float(ms->width), float(ms->height), 0.0f, 1.0f};
    const VkRect2D sc{{0, 0}, {fw, fh}};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
    stCopies++;
    return true;
}

// The samples of the target and of its depth surface, made or filled as needed. Returns the depth's samples, or
// nullptr when they could not be made (the draw is then made with one sample).
Image* Renderer::Impl::PrepareSamples(RenderTarget& rt, const ImageRef& depth, uint64_t depthSeq, uint32_t samples) {
    if (!rt.msColor || uint32_t(rt.msColor->samples) != samples || rt.msColor->format != rt.color->format ||
        rt.msColor->width != rt.width || rt.msColor->height != rt.height) {
        if (encRt == &rt) EndEncoder();
        rt.msColor = MakeImage(rt.color->format, rt.width, rt.height, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 1, 1,
                               VK_IMAGE_VIEW_TYPE_2D, nullptr, samples);
        rt.msSeq = ~0ull;
        if (!rt.msColor) return nullptr;
    }
    if (rt.msSeq != rt.writeSeq) {
        if (encRt == &rt) EndEncoder();
        if (!FillSamples(rt.color, rt.msColor, rt.fmtKind)) return nullptr;
        rt.msSeq = rt.writeSeq;
    }
    if (msDepths.size() > 64u) std::erase_if(msDepths, [](const auto& e) { return e.second.plain.expired(); });
    MsDepth& d = msDepths[depth.get()];
    if (d.plain.lock() != depth || !d.tex || uint32_t(d.tex->samples) != samples) {
        if (encDepth == depth.get()) EndEncoder();
        d.plain = depth;
        d.tex = MakeImage(depth->format, depth->width, depth->height, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 1, 1,
                          VK_IMAGE_VIEW_TYPE_2D, nullptr, samples);
        d.seq = ~0ull;
        if (!d.tex) return nullptr;
    }
    if (d.seq != depthSeq) {
        if (encDepth == depth.get()) EndEncoder();
        if (!FillSamples(depth, d.tex, 0)) return nullptr;
        d.seq = depthSeq;
    }
    return d.tex.get();
}

// ---- depth -----------------------------------------------------------------------------------------

void Renderer::Impl::ClearDepthTex(const ImageRef& tex, float depth, int stencil, bool clearDepth) {
    if (!tex) return;
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    Barrier(cmd);
    VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    da.imageView = tex->view;
    da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    da.loadOp = clearDepth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    da.clearValue.depthStencil = {depth, 0u};
    VkRenderingAttachmentInfo sa = da; // the plane not cleared keeps its contents
    sa.loadOp = stencil >= 0 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    sa.clearValue.depthStencil = {depth, uint32_t(std::max(stencil, 0)) & 0xFFu};
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {tex->width, tex->height}};
    ri.layerCount = 1;
    ri.pDepthAttachment = &da;
    if (tex->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &sa;
    vkCmdBeginRendering(cmd, &ri);
    vkCmdEndRendering(cmd);
}

void Renderer::Impl::ClearDepth(RenderTarget& rt, float depth) {
    ClearDepthTex(rt.depth, depth);
    rt.depthSeq++;
}

DepthBuffer* Renderer::Impl::GetDepthBuffer(uint32_t dbBase, uint32_t w, uint32_t h, bool stencil) {
    auto it = depthBufs.find(dbBase);
    if (it != depthBufs.end() && it->second.tex && it->second.width >= w && it->second.height >= h && it->second.stencil == stencil)
        return &it->second;
    DepthBuffer old = (it != depthBufs.end()) ? it->second : DepthBuffer{};
    const uint32_t nw = std::max(w, old.width), nh = std::max(h, old.height);
    // Depth is kept as 32-bit float whatever the guest's depth format; a format with a stencil plane
    // (DB_DEPTH_INFO: 8_24, 8_24_FLOAT, X24_8_32_FLOAT) gets the host's depth format that has one.
    ImageRef tex = MakeImage(stencil ? depthStencilFormat : VK_FORMAT_D32_SFLOAT, nw, nh,
                             VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    if (!tex) return nullptr;
    ClearDepthTex(tex, 1.0f, 0);
    // Growing keeps both planes. NOT DONE: when the guest binds the same memory with a format of the
    // other kind (with / without stencil), the old contents are not carried over; the chip would
    // reinterpret the bytes.
    if (old.tex && old.stencil == stencil) CopyImage(old.tex, old.width, old.height, tex);
    if (FirstUse(6, stencil ? 1u : 0u))
        std::printf("[VKR-FEATURE] depth buffer %s a stencil plane: %08x %ux%u\n", stencil ? "with" : "without", dbBase, nw, nh);
    if (encDepth == old.tex.get() && old.tex) EndEncoder();
    DepthBuffer& d = depthBufs[dbBase];
    d = DepthBuffer{};
    d.tex = tex; d.width = nw; d.height = nh; d.seq = old.seq + 1; d.stencil = stencil;
    return &d;
}

// ---- render targets --------------------------------------------------------------------------------

void Renderer::Impl::ReadColor(const RenderTarget& rt, std::vector<uint8_t>& out) {
    ReadImage(rt.color, rt.width, rt.height, RtTexelBytes(rt.fmtKind), out);
}

RenderTarget* Renderer::Impl::LatestRt(uint32_t base) {
    auto it = latestRtByBase.find(base);
    return it != latestRtByBase.end() ? it->second : nullptr;
}

static constexpr VkImageUsageFlags kRtUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

RenderTarget* Renderer::Impl::GetOrCreateRenderTarget(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch,
                                                      uint32_t cb0Format, uint32_t slice) {
    uint64_t key = RtKey(cb0Base, width, height, slice);
    auto it = rtCache.find(key);
    const uint32_t kind = CbFormatToKind(cb0Format);
    if (it != rtCache.end() && !CompatibleTarget(it->second.fmtKind, kind)) {
        // Rebinding the same address for BC block output must not reuse
        // an RGBA8 attachment. Keep the independent depth surface.
        auto color = MakeImage(RtFormat(kind), width, height, kRtUsage);
        if (!color) return nullptr;
        if (encRt == &it->second) EndEncoder();
        auto& rt = it->second;
        rt.color = color;
        rt.fmtKind = kind;
        rt.guestFmt = cb0Format;
        rt.selfCopy = rt.mipChain = nullptr;
        rt.asTex = {};
        rt.resident = rt.dirtyGpu = rt.sliced = false;
        rt.writeSeq = 0;
        RenderTarget* best = nullptr;
        for (auto& [rk, candidate] : rtCache) {
            if (candidate.cb0Base == cb0Base && (!best || candidate.writeSeq > best->writeSeq)) best = &candidate;
        }
        latestRtByBase[cb0Base] = best;
    }
    if (it != rtCache.end()) {
        it->second.pitch = pitch;
        return &it->second;
    }
    RenderTarget rt{};
    rt.cb0Base = cb0Base;
    rt.pitch = pitch;
    rt.width = width;
    rt.height = height;
    rt.fmtKind = kind;
    rt.guestFmt = cb0Format;
    rt.slice = slice;
    rt.color = MakeImage(RtFormat(rt.fmtKind), width, height, kRtUsage);
    rt.depth = MakeImage(VK_FORMAT_D32_SFLOAT, width, height, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    if (!rt.color || !rt.depth) return nullptr;
    auto [ins, _] = rtCache.emplace(key, rt); // map nodes stay valid across later insertions
    latestRtByBase.try_emplace(cb0Base, &ins->second);
    ClearDepth(ins->second, 1.0f);
    return &ins->second;
}

RenderTarget* Renderer::Impl::DepthOnlyTarget(uint32_t width, uint32_t height) {
    const uint32_t key = (width << 16) | height;
    auto it = depthOnlyRts.find(key);
    if (it != depthOnlyRts.end()) return &it->second;
    RenderTarget rt{};
    rt.width = width; rt.height = height; rt.pitch = width;
    rt.resident = true;
    rt.color = MakeImage(VK_FORMAT_R8G8B8A8_UNORM, width, height, kRtUsage);
    if (!rt.color) return nullptr;
    return &depthOnlyRts.emplace(key, rt).first->second;
}

void Renderer::Impl::KickIntWrites() {
    if (!intKick) return;
    intKick = false;
    Submit();
}

void Renderer::Impl::ResolveIntWrites(console::Bus& bus) {
    if (intWrites.empty()) return;
    static const bool s_hitchInt = debug::Value("hitch") != nullptr;
    const double t0 = s_hitchInt ? Seconds() : 0;
    KickIntWrites();
    std::vector<uint8_t> px;
    for (const IntWrite& w : intWrites) {
        const uint32_t eb = RtTexelBytes(w.fmtKind);
        if (!ReadImage(w.color, w.width, w.height, eb, px)) continue;
        uint8_t* dst = bus.GetPhysPtr(w.base, w.span);
        if (!dst) continue;
        // Components are stored little-endian, X first: the 16 (or 8) bytes of a texel are the block's bytes.
        for (uint32_t y = 0; y < w.height; y++) {
            for (uint32_t x = 0; x < w.width; x++) {
                const uint32_t off = ComputeTexelByteOffset(x, y, w.pitch, eb * 8u, w.tileMode, w.swizzle);
                if (off + eb <= w.span) std::memcpy(dst + off, px.data() + (size_t(y) * w.width + x) * eb, eb);
            }
        }
    }
    if (s_hitchInt) {
        static double s_secs = 0; static uint32_t s_n = 0, s_targets = 0;
        s_secs += Seconds() - t0; s_n++; s_targets += uint32_t(intWrites.size());
        if (s_n == 100) {
            std::printf("[HITCH] 100 compression readbacks (%u targets): %.1f ms\n", s_targets, s_secs * 1e3);
            s_secs = 0; s_n = 0; s_targets = 0;
        }
    }
    intWrites.clear();
    intLo = 0xFFFFFFFFu;
    intHi = 0;
}

void Renderer::Impl::FlushRenderTarget(console::Bus& bus, uint32_t cb0Base) {
    ResolveIntWrites(bus);
    RenderTarget* latest = LatestRt(cb0Base);
    if (!latest || !latest->dirtyGpu || latest->sliced) return;
    if (IntegerTarget(latest->fmtKind)) return; // integer targets are written back after every draw
    static const bool s_hitchRb = debug::Value("hitch") != nullptr;
    const double rb0 = s_hitchRb ? Seconds() : 0;
    const uint32_t rbDraws = batchDraws;
    RenderTarget& rt = *latest;
    uint32_t pitch = rt.pitch ? rt.pitch : rt.width;
    const bool r8 = (rt.guestFmt == 1u);  // FMT_8 target: one byte per pixel in guest RAM
    const bool rg8 = (rt.guestFmt == 7u); // FMT_8_8 target: two bytes per pixel in guest RAM
    const uint32_t bpp = r8 ? 1u : rg8 ? 2u : 4u;
    uint8_t* guestCb = bus.GetPhysPtr(rt.cb0Base, pitch * rt.height * bpp);
    if (!guestCb) return;

    std::vector<uint8_t> px;
    ReadColor(rt, px); // runs everything recorded and waits
    if (px.empty()) return;
    if (s_hitchRb) {
        static double s_secs = 0; static uint32_t s_n = 0; static uint64_t s_px = 0, s_draws = 0;
        s_secs += Seconds() - rb0; s_n++; s_px += uint64_t(rt.width) * rt.height; s_draws += rbDraws;
        if (s_n == 100) {
            std::printf("[HITCH] 100 render target readbacks: waited %.1f ms for the GPU (%.0f draws pending each), %.0f pixels each; last %08x %ux%u fmt %u\n",
                        s_secs * 1e3, double(s_draws) / 100.0, double(s_px) / 100.0, rt.cb0Base, rt.width, rt.height, rt.guestFmt);
            s_secs = 0; s_n = 0; s_px = 0; s_draws = 0;
        }
    }
    std::vector<uint8_t> row8((r8 || rg8) ? rt.width * 4u : 0u);
    for (uint32_t y = 0; y < rt.height; y++) {
        const uint8_t* srcRow = px.data() + size_t(y) * rt.width * RtTexelBytes(rt.fmtKind);
        if (rt.fmtKind == 4u) {
            std::memcpy(guestCb + y * pitch * 4u, srcRow, rt.width * 4u);
        } else if (r8) {
            RtRowToRgba8(rt.fmtKind, srcRow, row8.data(), rt.width);
            for (uint32_t x = 0; x < rt.width; x++) guestCb[y * pitch + x] = row8[x * 4u];
        } else if (rg8) {
            RtRowToRgba8(rt.fmtKind, srcRow, row8.data(), rt.width);
            uint8_t* dst = guestCb + y * pitch * 2u;
            for (uint32_t x = 0; x < rt.width; x++) {
                dst[x * 2u] = row8[x * 4u];
                dst[x * 2u + 1u] = row8[x * 4u + 1u];
            }
        } else {
            RtRowToRgba8(rt.fmtKind, srcRow, guestCb + y * pitch * 4u, rt.width);
        }
    }
    rt.dirtyGpu = false;
}

bool Renderer::Impl::ReadRenderTargetRgba8(uint32_t cb0Base, uint32_t w, uint32_t h, std::vector<uint8_t>& out, bool allowAsync) {
    RenderTarget* latest = LatestRt(cb0Base);
    if (!latest || !latest->resident || !latest->dirtyGpu || latest->sliced || !latest->color || latest->fmtKind != 0u)
        return false;
    if (w > latest->width || h > latest->height) return false;
    const size_t rowBytes = size_t(w) * 4u;
    const size_t totalBytes = rowBytes * h;
    // Double-buffered: the copy of this frame is recorded and submitted, and the one of the frame before is
    // handed out, so the GPU thread does not wait for the host GPU every frame. Non-primary callers (the
    // hardware overlay) wait for their own copy, so that primary and overlay never swap slots.
    const uint32_t cur = readbackCur, prev = cur ^ 1u;
    AsyncReadback& dst = readback[cur];
    if (!dst.buf || dst.buf->size < totalBytes) {
        WaitFor(dst.serial); // the old buffer may still be written
        dst.buf = MakeBuffer(std::max<size_t>(totalBytes, 4u << 20), VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true);
        dst.valid = false;
    }
    if (!dst.buf) return false;
    WaitFor(dst.serial);
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    Barrier(cmd);
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cmd, latest->color->image, VK_IMAGE_LAYOUT_GENERAL, dst.buf->buffer, 1, &c);
    dst.serial = batch->serial;
    Submit();
    dst.w = w; dst.h = h;
    const AsyncReadback* ready = &dst;
    if (allowAsync) {
        dst.valid = true;
        readbackCur = prev;
        if (readback[prev].valid && readback[prev].w == w && readback[prev].h == h) ready = &readback[prev];
    } else {
        dst.valid = false;
    }
    WaitFor(ready->serial);
    vmaInvalidateAllocation(vma, ready->buf->alloc, 0, totalBytes);
    out.resize(totalBytes);
    std::memcpy(out.data(), ready->buf->mapped, totalBytes);
    return true;
}

// ---- clears and copies the GPU model asks for --------------------------------------------------------

bool Renderer::Impl::GpuClear(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, bool srgb, const float rgba[4]) {
    if (cb0Base == 0 || width == 0 || height == 0 || width > kMaxSurface || height > kMaxSurface) return false;
    if (IntegerTarget(CbFormatToKind(cb0Format))) return false;
    RenderTarget* rt = GetOrCreateRenderTarget(cb0Base, width, height, pitch, cb0Format);
    if (!rt) return false;
    VkClearColorValue c{};
    for (int i = 0; i < 4; i++) c.float32[i] = (rt->fmtKind == 1u) ? rgba[i] : std::min(1.0f, std::max(0.0f, rgba[i]));
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    Barrier(cmd);
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = srgb && rt->color->srgbView ? rt->color->srgbView : rt->color->view;
    ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color = c;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {rt->width, rt->height}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cmd, &ri);
    vkCmdEndRendering(cmd);
    rt->resident = true; // GPU-authoritative without uploading guest RAM
    rt->dirtyGpu = true;
    TouchRt(*rt);
    return true;
}

bool Renderer::Impl::GpuClearDepth(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, float depth, uint32_t dbBase,
                                   bool dbStencil, int stencil, bool clearDepth) {
    if (width == 0 || height == 0 || width > kMaxSurface || height > kMaxSurface) return false;
    depth = std::min(1.0f, std::max(0.0f, depth));
    if (dbBase) {
        DepthBuffer* d = GetDepthBuffer(dbBase, width, height, dbStencil);
        if (!d) return false;
        if (stencil >= 0 && FirstUse(4, 2u)) std::printf("[VKR-FEATURE] stencil clear to %d (depth buffer %08x)\n", stencil, dbBase);
        ClearDepthTex(d->tex, depth, dbStencil ? stencil : -1, clearDepth);
        d->seq++;
        return true;
    }
    if (cb0Base == 0 || !clearDepth) return false;
    RenderTarget* rt = GetOrCreateRenderTarget(cb0Base, width, height, pitch, cb0Format);
    if (!rt) return false;
    ClearDepth(*rt, depth);
    return true;
}

bool Renderer::Impl::GpuBlit(uint32_t dstBase, uint32_t dstW, uint32_t dstH, uint32_t dstPitch, uint32_t dstFormat, uint32_t srcBase, uint32_t srcW, uint32_t srcH,
                             bool resolve, uint32_t rectW, uint32_t rectH) {
    if (srcBase == dstBase || IntegerTarget(CbFormatToKind(dstFormat))) return false;
    auto sit = rtCache.find(RtKey(srcBase, srcW, srcH));
    RenderTarget* src = (sit != rtCache.end()) ? &sit->second : LatestRt(srcBase);
    if (!src || !src->resident) return false;
    if (dstBase == 0 || dstW == 0 || dstH == 0 || dstW > kMaxSurface || dstH > kMaxSurface) return false;
    RenderTarget* dst = GetOrCreateRenderTarget(dstBase, dstW, dstH, dstPitch, dstFormat);
    if (!dst || dst == src || IntegerTarget(dst->fmtKind)) return false;
    if (resolve) {
        // The resolve copies pixel for pixel: the part both surfaces have, unscaled and unfiltered. The rest of a
        // larger destination is kept, which means it has to hold its guest contents first.
        const uint32_t cw = std::min({srcW, src->width, dst->width}), ch = std::min({srcH, src->height, dst->height});
        if (FirstUse(5, 8u))
            std::printf("[VKR-FEATURE] resolve copy %08x %ux%u -> %08x %ux%u (%ux%u copied)\n", srcBase, src->width, src->height, dstBase, dst->width, dst->height, cw, ch);
        if (cw < dst->width || ch < dst->height) {
            if (!dst->resident) return false; // not held by the renderer yet: the caller copies in guest memory
            ScaledCopy(src->color, cw, ch, dst->color, dst->fmtKind, true, cw, ch);
        } else {
            ScaledCopy(src->color, cw, ch, dst->color, dst->fmtKind, true);
        }
    } else {
        ScaledCopy(src->color, std::min(srcW, src->width), std::min(srcH, src->height), dst->color, dst->fmtKind, false, rectW, rectH);
    }
    dst->resident = true;
    dst->dirtyGpu = true;
    TouchRt(*dst);
    return true;
}

} // namespace host
