// Hand-assembled R700 programs through the shader translator, compiled to SPIR-V and run by Vulkan for one pixel.
// This checks the translator against its own reading of the instruction set (loops, calls, the rarer ALU
// and texture instructions), not against the chip: few guest programs use these, so nothing else runs them.
// Without a Vulkan 1.3 device the programs are translated and compiled but not run (and the check is skipped).
// SHADER_RUN_DUMP=<part of a test's name> prints its translation.
#include "console/memory.h"
#include "host/gpu/shader.h"
#include "host/gpu/vk_context.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kPc = 0x10100000;
console::Bus* g_bus;

// A program under assembly: control-flow instructions first, clauses from qword 32 on.
struct Prog {
    std::vector<uint32_t> cf;      // two words each
    std::vector<uint32_t> body;    // two words per qword, starting at qword kBody
    static constexpr uint32_t kBody = 32;
    uint32_t Here() const { return kBody + uint32_t(body.size() / 2); }
    void Cf(uint32_t inst, uint32_t addr = 0, uint32_t w1extra = 0) { cf.push_back(addr); cf.push_back((inst << 23) | w1extra); }
    void Write() const {
        for (uint32_t i = 0; i < 512; i++) g_bus->Write32(kPc + i * 4, 0);
        for (size_t i = 0; i < cf.size(); i++) g_bus->Write32(kPc + uint32_t(i) * 4, __builtin_bswap32(cf[i]));
        for (size_t i = 0; i < body.size(); i++) g_bus->Write32(kPc + (kBody * 2 + uint32_t(i)) * 4, __builtin_bswap32(body[i]));
    }
};

constexpr uint32_t kEop = 1u << 21;
constexpr uint32_t kLit = 253, kPV = 254, kZero = 248, kOne = 249;
enum { X, Y, Z, W };

struct Src { uint32_t sel, chan; bool rel = false, neg = false; };
// A two-source ALU instruction. flags: bit 0 last of its group, bit 1 no write, bit 2 update the execute mask
// and the predicate, bit 3 relative destination.
void Op2(Prog& p, uint32_t inst, uint32_t dst, uint32_t dstChan, Src a, Src b, uint32_t flags = 1, uint32_t indexMode = 0) {
    p.body.push_back(a.sel | (uint32_t(a.rel) << 9) | (a.chan << 10) | (uint32_t(a.neg) << 12) | (b.sel << 13) | (uint32_t(b.rel) << 22) |
                     (b.chan << 23) | (uint32_t(b.neg) << 25) | (indexMode << 26) | ((flags & 1u) << 31));
    p.body.push_back(((flags & 4u) ? 0xCu : 0u) | ((flags & 2u) ? 0u : 0x10u) | (inst << 7) | (dst << 21) | ((flags & 8u) ? 1u << 28 : 0u) | (dstChan << 29));
}
void Op3(Prog& p, uint32_t inst, uint32_t dst, uint32_t dstChan, Src a, Src b, Src c, bool last = true) {
    p.body.push_back(a.sel | (a.chan << 10) | (b.sel << 13) | (b.chan << 23) | (uint32_t(last) << 31));
    p.body.push_back(c.sel | (c.chan << 10) | (inst << 13) | (dst << 21) | (dstChan << 29));
}
void Lit(Prog& p, float a, float b = 0.0f) {
    uint32_t w[2]; std::memcpy(&w[0], &a, 4); std::memcpy(&w[1], &b, 4);
    p.body.push_back(w[0]); p.body.push_back(w[1]);
}
void LitI(Prog& p, uint32_t a, uint32_t b = 0) { p.body.push_back(a); p.body.push_back(b); }
// The control-flow instruction for the ALU clause assembled since `start`.
void AluCf(Prog& p, uint32_t start, uint32_t kind = 0x8) { p.cf.push_back(start); p.cf.push_back((kind << 26) | ((p.Here() - start - 1u) << 18)); }
void TexCf(Prog& p, uint32_t start) { p.cf.push_back(start); p.cf.push_back((0x01u << 23) | (((p.Here() - start) / 2u - 1u) << 10)); }
// A texture instruction: coordinates from all four components of `src`, all four results into `dst`.
void Tex(Prog& p, uint32_t inst, uint32_t res, uint32_t src, uint32_t dst, bool normalised = true) {
    p.body.push_back(inst | (res << 8) | (src << 16));
    p.body.push_back(dst | (0u << 9) | (1u << 12) | (2u << 15) | (3u << 18) | (normalised ? 0xFu << 28 : 0u));
    p.body.push_back((res << 15) | (0u << 20) | (1u << 23) | (2u << 26) | (3u << 29));
    p.body.push_back(0);
}
// Colour export of register `gpr`, ending the program.
void ExportEnd(Prog& p, uint32_t gpr) { p.cf.push_back(gpr << 15); p.cf.push_back((0x28u << 23) | kEop | 0u | (1u << 3) | (2u << 6) | (3u << 9)); }

int g_failed = 0;
void Fail(const char* name, const char* what) { std::fprintf(stderr, "%s: %s\n", name, what); g_failed++; }

// GLSL to SPIR-V; a failure is a failed check.
std::vector<uint32_t> Compile(const char* name, VkShaderStageFlagBits stage, const std::string& src) {
    std::string err;
    auto spirv = host::vk::CompileGlsl(stage, src, name, &err);
    if (spirv.empty()) {
        std::fprintf(stderr, "%s: the translation does not compile:\n%s\n", name, err.c_str());
        g_failed++;
    }
    return spirv;
}

// ---- the Vulkan side: one RGBA32F pixel drawn by a pixel program, with the renderer's binding layout --------------
struct Gpu {
    host::vk::Context* vk = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    struct Img { VkImage image = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; };
    Img target, tex, cube;
    VkImageView texArray = VK_NULL_HANDLE;
    VkBuffer consts = VK_NULL_HANDLE, scale = VK_NULL_HANDLE, readback = VK_NULL_HANDLE;
    VkDeviceMemory constsMem = VK_NULL_HANDLE, scaleMem = VK_NULL_HANDLE, readbackMem = VK_NULL_HANDLE;
    void* constsMap = nullptr; void* readbackMap = nullptr;
    static constexpr VkDeviceSize kConstBytes = 64u << 10;

    Img MakeImage(uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, VkImageUsageFlags usage, bool cubeMap) {
        Img r;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.flags = cubeMap ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0u;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R32G32B32A32_SFLOAT;
        ici.extent = {w, h, 1};
        ici.mipLevels = levels;
        ici.arrayLayers = layers;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = usage;
        if (!vk->MakeImage(ici, r.image, r.mem)) return r;
        r.view = View(r.image, cubeMap ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D, levels, layers);
        return r;
    }
    VkImageView View(VkImage image, VkImageViewType type, uint32_t levels, uint32_t layers) {
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = image;
        vci.viewType = type;
        vci.format = VK_FORMAT_R32G32B32A32_SFLOAT;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers};
        VkImageView v = VK_NULL_HANDLE;
        vkCreateImageView(dev, &vci, nullptr, &v);
        return v;
    }
    bool HostBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer& b, VkDeviceMemory& m, void** map) {
        if (!vk->MakeBuffer(size, usage, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b, m)) return false;
        return vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map) == VK_SUCCESS;
    }
    // One command buffer, run to its end.
    template <class F> bool Run(F record) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = cmdPool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkCommandBuffer cmd;
        if (vkAllocateCommandBuffers(dev, &ai, &cmd) != VK_SUCCESS) return false;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);
        record(cmd);
        vkEndCommandBuffer(cmd);
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence;
        vkCreateFence(dev, &fci, nullptr, &fence);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        bool ok;
        {
            std::lock_guard<std::mutex> lock(vk->queueLock);
            ok = vkQueueSubmit(vk->queue, 1, &si, fence) == VK_SUCCESS;
        }
        ok = ok && vkWaitForFences(dev, 1, &fence, VK_TRUE, ~0ull) == VK_SUCCESS;
        vkDestroyFence(dev, fence, nullptr);
        vkFreeCommandBuffers(dev, cmdPool, 1, &cmd);
        return ok;
    }
    static void Barrier(VkCommandBuffer cmd) {
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
    }
    static void ToGeneral(VkCommandBuffer cmd, VkImage image, uint32_t levels, uint32_t layers) {
        VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        ib.srcStageMask = ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        ib.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = image;
        ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &ib;
        vkCmdPipelineBarrier2(cmd, &di);
    }

    bool Init() {
        vk = host::vk::Get();
        if (!vk) return false;
        dev = vk->device;
        // The renderer's layout (vk_renderer.cpp): storage buffers 0-3, sampled images 16-63, samplers 64-79,
        // the vertex stage's images 80-95 and samplers 96-111, the geometry stage's storage buffers 112-118.
        std::vector<VkDescriptorSetLayoutBinding> b;
        const VkShaderStageFlags all = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        auto add = [&](uint32_t from, uint32_t to, VkDescriptorType t) { for (uint32_t i = from; i < to; i++) b.push_back({i, t, 1, all, nullptr}); };
        add(0, 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        add(16, 64, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
        add(64, 80, VK_DESCRIPTOR_TYPE_SAMPLER);
        add(80, 96, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
        add(96, 112, VK_DESCRIPTOR_TYPE_SAMPLER);
        add(112, 119, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = uint32_t(b.size());
        li.pBindings = b.data();
        if (vkCreateDescriptorSetLayout(dev, &li, nullptr, &setLayout) != VK_SUCCESS) return false;
        const VkPushConstantRange pc{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT, 0, uint32_t(sizeof(host::GeometryParams))};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &setLayout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pc;
        if (vkCreatePipelineLayout(dev, &pli, nullptr, &pipeLayout) != VK_SUCCESS) return false;
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1100}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 6400},
                                              {VK_DESCRIPTOR_TYPE_SAMPLER, 3200}};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = 100;
        dp.poolSizeCount = 3;
        dp.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(dev, &dp, nullptr, &pool) != VK_SUCCESS) return false;
        VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cp.queueFamilyIndex = vk->queueFamily;
        if (vkCreateCommandPool(dev, &cp, nullptr, &cmdPool) != VK_SUCCESS) return false;
        // A triangle over the whole target; the pixel program's inputs all zero.
        std::string vsrc = "#version 450\n";
        for (int i = 0; i < 16; i++) vsrc += "layout(location = " + std::to_string(i) + ") out vec4 o" + std::to_string(i) + ";\n";
        vsrc += "void main() {\n  gl_Position = vec4(gl_VertexIndex == 1 ? 3.0 : -1.0, gl_VertexIndex == 2 ? 3.0 : -1.0, 0.5, 1.0);\n";
        for (int i = 0; i < 16; i++) vsrc += "  o" + std::to_string(i) + " = vec4(0.0);\n";
        vsrc += "}\n";
        const auto vspv = Compile("test vertex program", VK_SHADER_STAGE_VERTEX_BIT, vsrc);
        if (vspv.empty() || !(vs = host::vk::MakeShader(dev, vspv))) return false;
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = VK_LOD_CLAMP_NONE;
        if (vkCreateSampler(dev, &sci, nullptr, &sampler) != VK_SUCCESS) return false;
        target = MakeImage(1, 1, 1, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, false);
        // An 8x4 texture with two levels whose texel (x, y) holds (x, y, level, 1), on every unit.
        tex = MakeImage(8, 4, 2, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false);
        cube = MakeImage(1, 1, 1, 6, VK_IMAGE_USAGE_SAMPLED_BIT, true);
        if (!target.view || !tex.view || !cube.view) return false;
        texArray = View(tex.image, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 2, 1);
        if (!HostBuffer(kConstBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, consts, constsMem, &constsMap)) return false;
        void* scaleMap = nullptr;
        if (!HostBuffer(84 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, scale, scaleMem, &scaleMap)) return false;
        if (!HostBuffer(4096, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, readback, readbackMem, &readbackMap)) return false;
        std::memset(constsMap, 0, kConstBytes);
        float texScale[84] = {};
        for (int i = 0; i < 16; i++) { texScale[i * 4] = texScale[i * 4 + 1] = 1.0f; texScale[i * 4 + 2] = texScale[i * 4 + 3] = 1e30f; }
        std::memcpy(scaleMap, texScale, sizeof texScale);
        float* px = static_cast<float*>(readbackMap);
        for (uint32_t l = 0, at = 0; l < 2; l++)
            for (uint32_t y = 0; y < (4u >> l); y++)
                for (uint32_t x = 0; x < (8u >> l); x++, at += 4) { px[at] = float(x); px[at + 1] = float(y); px[at + 2] = float(l); px[at + 3] = 1.0f; }
        return Run([&](VkCommandBuffer cmd) {
            ToGeneral(cmd, target.image, 1, 1);
            ToGeneral(cmd, tex.image, 2, 1);
            ToGeneral(cmd, cube.image, 1, 6);
            const VkBufferImageCopy c[2] = {{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {8, 4, 1}},
                                            {8 * 4 * 16, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, 1}, {0, 0, 0}, {4, 2, 1}}};
            vkCmdCopyBufferToImage(cmd, readback, tex.image, VK_IMAGE_LAYOUT_GENERAL, 2, c);
            Barrier(cmd);
        });
    }

    // Runs the pixel program for one pixel; `out` is its colour.
    bool RunPixel(const char* name, const host::CompiledShader& cs, float out[4]) {
        const auto spirv = Compile(name, VK_SHADER_STAGE_FRAGMENT_BIT, cs.source);
        if (spirv.empty()) return false;
        if ((256u + cs.ubTotal + 1u) * 16u > kConstBytes) { Fail(name, "too many constants for the test"); return false; }
        VkShaderModule ps = host::vk::MakeShader(dev, spirv);
        VkPipelineShaderStageCreateInfo st[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = ps; st[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const VkViewport viewport{0, 0, 1, 1, 0, 1};
        const VkRect2D scissor{{0, 0}, {1, 1}};
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        vp.pViewports = &viewport;
        vp.pScissors = &scissor;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState ca{};
        ca.colorWriteMask = 0xFu;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &ca;
        const VkFormat fmt = VK_FORMAT_R32G32B32A32_SFLOAT;
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = 1;
        ri.pColorAttachmentFormats = &fmt;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gp.pNext = &ri;
        gp.stageCount = 2;
        gp.pStages = st;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vp;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pColorBlendState = &cb;
        gp.layout = pipeLayout;
        VkPipeline pipe = VK_NULL_HANDLE;
        if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, nullptr, &pipe) != VK_SUCCESS) {
            vkDestroyShaderModule(dev, ps, nullptr);
            Fail(name, "no pipeline");
            return false;
        }
        vkResetDescriptorPool(dev, pool, 0);
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &setLayout;
        VkDescriptorSet set;
        vkAllocateDescriptorSets(dev, &dai, &set);
        // Every binding written (the program uses some of them).
        std::vector<VkDescriptorBufferInfo> bufs;
        std::vector<VkDescriptorImageInfo> imgs;
        bufs.reserve(8); imgs.reserve(128);
        std::vector<VkWriteDescriptorSet> w;
        auto write = [&](uint32_t binding, VkDescriptorType t) {
            VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            x.dstSet = set; x.dstBinding = binding; x.descriptorCount = 1; x.descriptorType = t;
            if (t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) x.pBufferInfo = &bufs.back(); else x.pImageInfo = &imgs.back();
            w.push_back(x);
        };
        for (uint32_t i = 0; i < 4; i++) {
            bufs.push_back({i & 2u ? scale : consts, 0, VK_WHOLE_SIZE});
            write(i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        }
        for (uint32_t i = 16; i < 112; i++) {
            const bool smp = (i >= 64 && i < 80) || i >= 96;
            imgs.push_back({smp ? sampler : VK_NULL_HANDLE, smp ? VK_NULL_HANDLE : (i >= 32 && i < 48) ? cube.view : (i >= 48 && i < 64) ? texArray : tex.view,
                            VK_IMAGE_LAYOUT_GENERAL});
            write(i, smp ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
        }
        vkUpdateDescriptorSets(dev, uint32_t(w.size()), w.data(), 0, nullptr);
        const bool ok = Run([&](VkCommandBuffer cmd) {
            Barrier(cmd);
            VkRenderingAttachmentInfo at{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            at.imageView = target.view;
            at.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            at.clearValue.color = {{-1.0f, -1.0f, -1.0f, -1.0f}};
            VkRenderingInfo rinfo{VK_STRUCTURE_TYPE_RENDERING_INFO};
            rinfo.renderArea = {{0, 0}, {1, 1}};
            rinfo.layerCount = 1;
            rinfo.colorAttachmentCount = 1;
            rinfo.pColorAttachments = &at;
            vkCmdBeginRendering(cmd, &rinfo);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 0, 1, &set, 0, nullptr);
            vkCmdDraw(cmd, 3, 1, 0, 0);
            vkCmdEndRendering(cmd);
            Barrier(cmd);
            const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {1, 1, 1}};
            vkCmdCopyImageToBuffer(cmd, target.image, VK_IMAGE_LAYOUT_GENERAL, readback, 1, &c);
            Barrier(cmd);
        });
        vkDestroyPipeline(dev, pipe, nullptr);
        vkDestroyShaderModule(dev, ps, nullptr);
        if (!ok) { Fail(name, "the draw did not run"); return false; }
        std::memcpy(out, readbackMap, 16);
        return true;
    }
} g_gpu;
bool g_run = false; // a Vulkan device runs the programs

// Translates the pixel program in memory, compiles it and runs it for one pixel. Returns false if it could
// not be run; `out` is the colour.
bool RunPixel(const char* name, host::R700ShaderCompiler& c, const uint32_t* cfConst, float out[4], const uint16_t* texDepth = nullptr) {
    static uint16_t noDepth[16] = {};
    const host::CompiledShader* cs = c.GetPixelShader(*g_bus, kPc, nullptr, 0, texDepth ? texDepth : noDepth, 0, 0, 0, 0, cfConst);
    if (!cs) { Fail(name, "no translation"); return false; }
    if (const char* dump = std::getenv("SHADER_RUN_DUMP"); dump && std::strstr(name, dump)) std::printf("---- %s\n%s\n", name, cs->source.c_str());
    if (!g_run) { Compile(name, VK_SHADER_STAGE_FRAGMENT_BIT, cs->source); return false; }
    return g_gpu.RunPixel(name, *cs, out);
}

void Expect(const char* name, host::R700ShaderCompiler& c, const uint32_t* cfConst, float x, float y, float z, float w) {
    float out[4];
    if (!RunPixel(name, c, cfConst, out)) return;
    const float want[4] = {x, y, z, w};
    for (int i = 0; i < 4; i++) {
        if (std::isnan(want[i])) continue; // not checked
        if (out[i] != want[i]) {
            std::fprintf(stderr, "%s: component %d is %g, expected %g\n", name, i, out[i], want[i]);
            g_failed++;
        }
    }
}

} // namespace

int main() {
    console::Bus bus;
    g_bus = &bus;
    g_run = g_gpu.Init();
    if (!g_run) std::printf("No Vulkan 1.3 device: the programs are translated and compiled but not run.\n");
    host::R700ShaderCompiler c;
    const float nc = NAN;
    uint32_t cfConst[99] = {};
    cfConst[0] = 5u | (2u << 12) | (3u << 24);   // pixel loop constant 0: five passes, index from 2 in steps of 3
    cfConst[1] = 100u | (1u << 24);              // 1: a hundred passes
    cfConst[2] = 4u | (1u << 24);                // 2: four passes
    cfConst[96] = 1u << 5;                       // pixel boolean constants: bit 5 set

    {   // A counted loop, and registers addressed by the loop index.
        Prog p;
        uint32_t a = p.Here();
        Op2(p, 0x19, 3, X, {kLit, X}, {kZero, X}, 0);     // R3.x = 7
        Op2(p, 0x19, 6, X, {kLit, Y}, {kZero, X}, 1);     // R6.x = 11
        Lit(p, 7.0f, 11.0f);
        AluCf(p, a);                                       // 0
        p.Cf(0x04, 4, 0u << 3);                            // 1 LOOP_START, constant 0, past the end: 4
        a = p.Here();
        Op2(p, 0x00, 0, X, {0, X}, {kOne, X}, 0);          // R0.x += 1
        Op2(p, 0x00, 0, Y, {0, Y}, {1, X, true}, 1, 4);    // R0.y += R[1 + aL].x
        AluCf(p, a);                                       // 2
        p.Cf(0x05, 2);                                     // 3 LOOP_END, back to 2
        ExportEnd(p, 0);                                   // 4
        p.Write();
        Expect("counted loop", c, cfConst, 5.0f, 18.0f, nc, nc);
        // The same program with another loop constant is another translation.
        uint32_t other[99] = {};
        other[0] = 2u | (5u << 12) | (1u << 24);           // two passes, index 5 and 6: R6 and R7
        Expect("counted loop, other constant", c, other, 2.0f, 11.0f, nc, nc);
        other[0] = 0;                                      // no pass at all
        Expect("loop of zero passes", c, other, 0.0f, 0.0f, nc, nc);
    }
    {   // if (x >= 3) break; inside a loop, and code after the condition.
        Prog p;
        p.Cf(0x06, 7, 1u << 3);                            // 0 LOOP_START_DX10, constant 1
        uint32_t a = p.Here();
        Op2(p, 0x00, 0, X, {0, X}, {kOne, X});             // R0.x += 1
        AluCf(p, a);                                       // 1
        a = p.Here();
        Op2(p, 0x22, 1, X, {0, X}, {kLit, X}, 1 | 2 | 4);  // PRED_SETGE R0.x, 3
        Lit(p, 3.0f);
        AluCf(p, a, 0x9);                                  // 2 ALU_PUSH_BEFORE
        p.Cf(0x0A, 6, 1);                                  // 3 JUMP past the POP, popping one itself
        p.Cf(0x09, 6);                                     // 4 LOOP_BREAK to the loop's end
        p.Cf(0x0E, 6, 1);                                  // 5 POP
        p.Cf(0x05, 1);                                     // 6 LOOP_END
        ExportEnd(p, 0);                                   // 7
        p.Write();
        Expect("loop with break", c, cfConst, 3.0f, nc, nc, nc);
    }
    {   // if (x >= 2) continue; y += 1;
        Prog p;
        p.Cf(0x04, 8, 2u << 3);                            // 0 LOOP_START, constant 2 (four passes)
        uint32_t a = p.Here();
        Op2(p, 0x00, 0, X, {0, X}, {kOne, X});
        AluCf(p, a);                                       // 1
        a = p.Here();
        Op2(p, 0x22, 1, X, {0, X}, {kLit, X}, 1 | 2 | 4);
        Lit(p, 2.0f);
        AluCf(p, a, 0x9);                                  // 2
        p.Cf(0x0A, 6, 1);                                  // 3 JUMP past the POP, popping one itself
        p.Cf(0x08, 7);                                     // 4 LOOP_CONTINUE to the loop's end
        p.Cf(0x0E, 6, 1);                                  // 5 POP
        a = p.Here();
        Op2(p, 0x00, 0, Y, {0, Y}, {kOne, X});             // R0.y += 1
        AluCf(p, a);                                       // 6
        p.Cf(0x05, 1);                                     // 7 LOOP_END
        ExportEnd(p, 0);                                   // 8
        p.Write();
        Expect("loop with continue", c, cfConst, 4.0f, 1.0f, nc, nc);
    }
    {   // ALU_BREAK: the pass in which the predicate fails is the last.
        Prog p;
        p.Cf(0x06, 4, 1u << 3);                            // 0
        uint32_t a = p.Here();
        Op2(p, 0x00, 0, X, {0, X}, {kOne, X}, 0);          // R0.x += 1
        Op2(p, 0x21, 1, Y, {kLit, X}, {0, X}, 1 | 2 | 4);  // PRED_SETGT 4, R0.x (same group: reads the old R0.x)
        Lit(p, 4.0f);
        AluCf(p, a, 0xE);                                  // 1 ALU_BREAK
        a = p.Here();
        Op2(p, 0x00, 0, Y, {0, Y}, {kOne, X});             // R0.y += 1
        AluCf(p, a);                                       // 2
        p.Cf(0x05, 1);                                     // 3
        ExportEnd(p, 0);                                   // 4
        p.Write();
        Expect("ALU_BREAK", c, cfConst, 5.0f, 4.0f, nc, nc);
    }
    {   // if (x > 0) y = 1; else if (x == 0) y = 2; else y = 3;  as the Wii U Menu's programs have it, without jumps.
        Prog p;
        uint32_t a = p.Here();
        Op2(p, 0x21, 1, X, {0, X}, {kZero, X}, 1 | 2 | 4); // PRED_SETGT R0.x, 0
        AluCf(p, a, 0x9);                                  // 0 ALU_PUSH_BEFORE
        a = p.Here();
        Op2(p, 0x19, 0, Y, {kOne, X}, {kZero, X});         // y = 1
        AluCf(p, a, 0xF);                                  // 1 ALU_ELSE_AFTER
        a = p.Here();
        Op2(p, 0x20, 1, X, {0, X}, {kZero, X}, 1 | 2 | 4); // PRED_SETE R0.x, 0
        AluCf(p, a, 0x9);                                  // 2 ALU_PUSH_BEFORE
        a = p.Here();
        Op2(p, 0x19, 0, Y, {kLit, X}, {kZero, X});         // y = 2
        Lit(p, 2.0f);
        AluCf(p, a, 0xF);                                  // 3 ALU_ELSE_AFTER
        a = p.Here();
        Op2(p, 0x19, 0, Y, {kLit, X}, {kZero, X});         // y = 3
        Lit(p, 3.0f);
        AluCf(p, a, 0xB);                                  // 4 ALU_POP2_AFTER
        a = p.Here();
        Op2(p, 0x19, 0, Z, {kLit, X}, {kZero, X});         // after it all: z = 7
        Lit(p, 7.0f);
        AluCf(p, a);                                       // 5
        ExportEnd(p, 0);                                   // 6
        p.Write();
        Expect("else-if chain", c, cfConst, 0.0f, 2.0f, 7.0f, nc);
    }
    {   // A subroutine after the program's end; a jump on a boolean constant.
        Prog p;
        p.Cf(0x12, 5);                                     // 0 CALL 5
        p.Cf(0x0A, 3, (2u << 8) | (5u << 3));              // 1 JUMP unless boolean 5 (set: no jump)
        uint32_t a = p.Here();
        Op2(p, 0x00, 0, Y, {0, Y}, {kOne, X});             // R0.y += 1
        AluCf(p, a);                                       // 2
        p.Cf(0x0A, 4, (3u << 8) | (5u << 3));              // 3 JUMP unless not boolean 5 (jumps)
        ExportEnd(p, 0);                                   // 4
        a = p.Here();
        Op2(p, 0x19, 0, X, {kLit, X}, {kZero, X});         // R0.x = 9
        Lit(p, 9.0f);
        AluCf(p, a);                                       // 5
        p.Cf(0x14);                                        // 6 RETURN
        p.Write();
        Expect("call and boolean constant", c, cfConst, 9.0f, 1.0f, nc, nc);
        uint32_t other[99] = {};
        Expect("boolean constant clear", c, other, 9.0f, 0.0f, nc, nc);
    }
    {   // Integer and the rarer float instructions.
        Prog p;
        uint32_t a = p.Here();
        // (one scalar-unit instruction to a group, as on the chip)
        Op2(p, 0x73, 1, X, {kLit, X}, {kLit, Y});          // R1.x = 7 * 6 (MULLO_INT)
        LitI(p, 7, 6);
        Op2(p, 0x20, 0, Z, {kOne, X}, {kOne, X}, 0);       // R0.z = PRED_SETE(1, 1): 0 when it holds
        Op2(p, 0x64, 0, Y, {kZero, X}, {kZero, X});        // R0.y = RECIP_CLAMPED(0)
        Op2(p, 0x78, 2, X, {kLit, X}, {kZero, X});         // R2.x = RECIP_UINT(16)
        LitI(p, 16);
        Op2(p, 0x6C, 0, X, {1, X}, {kZero, X});            // R0.x = INT_TO_FLT(R1.x) = 42
        Op2(p, 0x6D, 0, W, {2, X}, {kZero, X});            // R0.w = UINT_TO_FLT(R2.x) = 2^28
        AluCf(p, a);
        ExportEnd(p, 0);
        p.Write();
        Expect("integer instructions", c, cfConst, 42.0f, 3.402823466e+38f, 0.0f, 268435456.0f);
    }
    {   // MUL_LIT, MAX4, the _FF reciprocal.
        Prog p;
        uint32_t a = p.Here();
        Op2(p, 0x19, 1, X, {kLit, X}, {kZero, X}, 0);      // R1 = (3, -2, 5, 1)
        Op2(p, 0x19, 1, Y, {kLit, Y}, {kZero, X}, 0);
        Op2(p, 0x19, 1, Z, {kLit, Z}, {kZero, X}, 0);
        Op2(p, 0x19, 1, W, {kOne, X}, {kZero, X}, 1);
        Lit(p, 3.0f, -2.0f); Lit(p, 5.0f, 0.0f);
        Op2(p, 0x53, 0, X, {1, X}, {kZero, X}, 0);         // MAX4(R1) -> R0.x
        Op2(p, 0x53, 0, Y, {1, Y}, {kZero, X}, 2);
        Op2(p, 0x53, 0, Z, {1, Z}, {kZero, X}, 2);
        Op2(p, 0x53, 0, W, {1, W}, {kZero, X}, 2 | 1);
        Op3(p, 0x0C, 0, Y, {1, X}, {1, Z}, {1, W}, false); // R0.y = MUL_LIT(3, 5, 1) = 15
        Op3(p, 0x0C, 0, Z, {1, X}, {1, Z}, {1, Y}, false); // R0.z = MUL_LIT(3, 5, -2) = -max
        Op2(p, 0x65, 0, W, {kZero, X}, {kZero, X}, 1);     // R0.w = RECIP_FF(0) = 0
        AluCf(p, a);
        ExportEnd(p, 0);
        p.Write();
        Expect("MAX4, MUL_LIT, RECIP_FF", c, cfConst, 5.0f, 15.0f, -3.402823466e+38f, 0.0f);
    }
    {   // Texel fetch and texture size. R1 = integers (3, 1, 0, 0): texel (3, 1) of level 0.
        Prog p;
        uint32_t a = p.Here();
        Op2(p, 0x19, 1, X, {kLit, X}, {kZero, X}, 0);
        Op2(p, 0x19, 1, Y, {kLit, Y}, {kZero, X}, 0);
        Op2(p, 0x19, 2, X, {kLit, W}, {kZero, X}, 0);      // R2 = (1, 0, 0, 0): size of level 1
        Op2(p, 0x19, 1, W, {kLit, Z}, {kZero, X}, 1);
        LitI(p, 3, 1); LitI(p, 0, 1);
        AluCf(p, a);
        a = p.Here();
        Tex(p, 0x03, 2, 1, 3, false);                      // LD -> R3
        Tex(p, 0x04, 2, 2, 4);                             // GET_TEXTURE_RESINFO -> R4
        TexCf(p, a);
        a = p.Here();
        Op2(p, 0x00, 0, X, {3, X}, {3, Y}, 0);             // R0.x = 3 + 1
        Op2(p, 0x6C, 0, Y, {4, X}, {kZero, X}, 0);         // R0.y = width of level 1 = 4
        Op2(p, 0x6C, 0, Z, {4, Y}, {kZero, X}, 0);         // R0.z = height = 2
        Op2(p, 0x6C, 0, W, {4, W}, {kZero, X}, 1);         // R0.w = levels = 2
        AluCf(p, a);
        ExportEnd(p, 0);
        p.Write();
        Expect("LD and GET_TEXTURE_RESINFO", c, cfConst, 4.0f, 4.0f, 2.0f, 2.0f);
    }
    {   // The other texture instructions: sampled with gradients, level, bias, level query. R1 = (0.25, 0.5, 0, 1).
        Prog p;
        uint32_t a = p.Here();
        Op2(p, 0x19, 1, X, {kLit, X}, {kZero, X}, 0);
        Op2(p, 0x19, 1, Y, {kLit, Y}, {kZero, X}, 0);
        Op2(p, 0x19, 1, W, {kOne, X}, {kZero, X}, 1);
        Lit(p, 0.25f, 0.5f);
        AluCf(p, a);
        a = p.Here();
        Tex(p, 0x0B, 0, 2, 0);                             // SET_GRADIENTS_H (zero)
        Tex(p, 0x0C, 0, 2, 0);                             // SET_GRADIENTS_V
        Tex(p, 0x14, 0, 1, 3);                             // SAMPLE_G -> R3: level 0
        Tex(p, 0x11, 0, 1, 4);                             // SAMPLE_L, level 1 -> R4
        Tex(p, 0x12, 0, 1, 5);                             // SAMPLE_LB
        Tex(p, 0x06, 0, 1, 6);                             // GET_LOD
        Tex(p, 0x07, 0, 1, 7);                             // GET_GRADIENTS_H
        Tex(p, 0x16, 0, 1, 8);                             // SAMPLE_G_LB
        TexCf(p, a);
        a = p.Here();
        Op2(p, 0x19, 0, X, {3, Z}, {kZero, X}, 0);         // level sampled with zero gradients: 0
        Op2(p, 0x19, 0, Y, {4, Z}, {kZero, X}, 0);         // level sampled with level 1: 1
        Op2(p, 0x19, 0, Z, {7, X}, {kZero, X}, 0);         // the coordinate does not change across the pixel: 0
        Op2(p, 0x19, 0, W, {3, W}, {kZero, X}, 1);
        AluCf(p, a);
        ExportEnd(p, 0);
        p.Write();
        Expect("SAMPLE_G, SAMPLE_L, GET_GRADIENTS", c, cfConst, 0.0f, 1.0f, 0.0f, 1.0f);
        // The comparison forms, on a plain and on a layered texture: compiled only.
        Prog q;
        a = q.Here();
        for (uint32_t inst = 0x18; inst <= 0x1F; inst++) Tex(q, inst, 1, 1, 3);
        TexCf(q, a);
        ExportEnd(q, 3);
        q.Write();
        float out[4];
        RunPixel("SAMPLE_C forms", c, cfConst, out);
    }
    {   // A vertex program with a loop, as a draw and as the stream-out variant for buffer 2: translated and compiled.
        Prog p;
        p.Cf(0x04, 3, 0u << 3);                            // 0 LOOP_START
        uint32_t a = p.Here();
        Op2(p, 0x00, 1, X, {1, X}, {kOne, X}, 1 | 8, 4);   // R[1 + aL].x += 1
        AluCf(p, a);                                       // 1
        p.Cf(0x05, 1);                                     // 2 LOOP_END
        p.cf.push_back(0u | (1u << 15) | (3u << 30)); p.cf.push_back((0x22u << 23) | (0xFu << 12));   // 3 MEM_STREAM2: R1 at dword 0
        p.cf.push_back(60u | (1u << 13) | (1u << 15)); p.cf.push_back((0x28u << 23) | kEop | (1u << 3) | (2u << 6) | (3u << 9)); // 4 position
        p.Write();
        uint32_t vsConst[99] = {};
        vsConst[32] = 3u | (1u << 24);                     // vertex loop constant 0
        const host::CompiledShader* draw = c.GetVertexShader(bus, kPc, 0, nullptr, nullptr, 0, 0, false, vsConst);
        const host::CompiledShader* so2 = c.GetVertexShader(bus, kPc, 0, nullptr, nullptr, 0, 3, false, vsConst);
        const host::CompiledShader* so0 = c.GetVertexShader(bus, kPc, 0, nullptr, nullptr, 0, 1, false, vsConst);
        if (!draw || !so2 || !so0) Fail("vertex program", "no translation");
        else {
            if (so2->soDwordMask != 0xFu) Fail("vertex program", "the stream-out variant for buffer 2 does not capture MEM_STREAM2");
            if (so0->soDwordMask != 0u) Fail("vertex program", "the stream-out variant for buffer 0 captures another buffer's writes");
            if (draw->source.find("lpCnt[ld] = 3") == std::string::npos) Fail("vertex program", "the vertex loop constant was not used");
            Compile("vertex program", VK_SHADER_STAGE_VERTEX_BIT, draw->source);
            Compile("vertex stream-out program", VK_SHADER_STAGE_COMPUTE_BIT, so2->source);
        }
    }
    if (g_failed) return 1;
    if (!g_run) { std::printf("shader_run_check: translated and compiled; not run (skipped)\n"); return 77; }
    std::printf("shader_run_check: all programs gave the expected values\n");
    return 0;
}
