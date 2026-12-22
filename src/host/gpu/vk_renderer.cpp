// The Vulkan renderer's core: submissions, object lifetime, uploads and readbacks, samplers, set-up, scan-out and
// the public interface (host::Renderer). See vk_renderer_impl.h for how the host GPU is driven.
#define VMA_IMPLEMENTATION
#define VMA_STATIC_VULKAN_FUNCTIONS 1
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#include "host/gpu/vk_renderer_impl.h"

namespace host {

namespace {

// Scaled copy between images: a triangle over the destination, sampling the source.
constexpr const char* kBlitVertex = R"(#version 450
layout(location = 0) out vec2 uv;
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
constexpr const char* kBlitFragment = R"(#version 450
layout(set = 0, binding = 0) uniform sampler2D src;
layout(push_constant) uniform P { vec2 scale; } p;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;
void main() { colour = texture(src, uv * p.scale); }
)";

} // namespace

// ---- submissions -------------------------------------------------------------------------------

uint64_t Renderer::Impl::Completed() {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(dev, timeline, &v);
    return v;
}

void Renderer::Impl::WaitFor(uint64_t serial) {
    if (!serial || Completed() >= serial) return;
    const double w0 = Seconds();
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &serial;
    vkWaitSemaphores(dev, &wi, UINT64_MAX);
    const double w = Seconds() - w0;
    stWaitSecs += w;
    o.gpuWaitSecs_ += w;
    stWaits++;
}

VkCommandBuffer Renderer::Impl::Cmd() {
    if (batch) return batch->cmd;
    const uint64_t done = Completed();
    Slot* s = nullptr;
    for (Slot& c : slots)
        if (c.serial <= done) { s = &c; break; }
    if (!s) {
        slots.emplace_back();
        s = &slots.back();
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pci.queueFamilyIndex = vk->queueFamily;
        vkCreateCommandPool(dev, &pci, nullptr, &s->pool);
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = s->pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        vkAllocateCommandBuffers(dev, &cai, &s->cmd);
        vkAllocateCommandBuffers(dev, &cai, &s->up);
    } else {
        vkResetCommandPool(dev, s->pool, 0);
        for (VkDescriptorPool p : s->descriptors) vkResetDescriptorPool(dev, p, 0);
    }
    s->descriptorsUsed = 0;
    s->serial = nextSerial;
    batch = s;
    upUsed = false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s->cmd, &bi);
    return s->cmd;
}

VkCommandBuffer Renderer::Impl::Up() {
    Cmd();
    if (!upUsed) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(batch->up, &bi);
        upUsed = true;
    }
    return batch->up;
}

VkDescriptorSet Renderer::Impl::NewSet(VkDescriptorSetLayout layout) {
    Cmd();
    for (;;) {
        if (batch->descriptorsUsed == batch->descriptors.size()) {
            const VkDescriptorPoolSize sizes[] = {
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096u * 8u},
                {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4096u * 8u},
                {VK_DESCRIPTOR_TYPE_SAMPLER, 4096u * 8u},
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 512u},
            };
            VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            dpi.maxSets = 4096u;
            dpi.poolSizeCount = 4;
            dpi.pPoolSizes = sizes;
            VkDescriptorPool p = VK_NULL_HANDLE;
            if (vkCreateDescriptorPool(dev, &dpi, nullptr, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
            batch->descriptors.push_back(p);
        }
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = batch->descriptors[batch->descriptorsUsed];
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(dev, &ai, &set) == VK_SUCCESS) return set;
        batch->descriptorsUsed++; // this pool is full: the next one
    }
}

void Renderer::Impl::Barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT;
    mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cmd, &di);
}

bool Renderer::Impl::Submit() {
    EndEncoder();
    if (!batch) return false;
    // What the CPU wrote into the rings (and mesh buffers, flushed where written) is made visible to the GPU.
    for (Buffer* b : {uboVs.get(), uboPs.get(), vbo.get(), ibo.get()})
        if (b) vmaFlushAllocation(vma, b->alloc, 0, VK_WHOLE_SIZE);
    if (upUsed) {
        Barrier(batch->up);
        vkEndCommandBuffer(batch->up);
    }
    Barrier(batch->cmd);
    vkEndCommandBuffer(batch->cmd);
    VkCommandBufferSubmitInfo cbs[2]{{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
    uint32_t n = 0;
    if (upUsed) cbs[n++].commandBuffer = batch->up;
    cbs[n++].commandBuffer = batch->cmd;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = timeline;
    signal.value = batch->serial;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = n;
    si.pCommandBufferInfos = cbs;
    si.signalSemaphoreInfoCount = 1;
    si.pSignalSemaphoreInfos = &signal;
    VkResult r;
    {
        std::lock_guard lock(vk->queueLock);
        r = vkQueueSubmit2(vk->queue, 1, &si, VK_NULL_HANDLE);
    }
    if (r != VK_SUCCESS) {
        // The device is lost: nothing will signal again. Waiting would hang the GPU thread for good.
        std::fprintf(stderr, "[VKR] submission failed (%d): the host GPU is lost\n", int(r));
        std::fflush(stderr);
        std::abort();
    }
    lastSubmitted = batch->serial;
    ringSets[ringCur].last = lastSubmitted;
    nextSerial++;
    batch = nullptr;
    upUsed = false;
    Collect();
    return true;
}

void Renderer::Impl::Flush(int reason) {
    EndEncoder();
    if (batch) {
        o.flushReasons_[reason & 7]++;
        Submit();
    }
    WaitFor(lastSubmitted); // also whatever was submitted without waiting
    for (auto& r : ringSets) r.last = 0;
    uboOff = vboOff = iboOff = stageOff = 0;
    batchDraws = 0;
    Collect();
}

bool Renderer::Impl::AllocRingSet(RingSet& r) {
    constexpr VkBufferUsageFlags uboUse = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    r.uboVs = MakeBuffer(kUboRing, uboUse, true);
    r.uboPs = MakeBuffer(kUboRing, uboUse, true);
    // (The vertex and index rings are also read by the compute programs of the geometry stage and stream-out.)
    r.vbo = MakeBuffer(kVboRing, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
    r.ibo = MakeBuffer(kIboRing, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
    r.stage = MakeBuffer(kStageRing, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
    return r.uboVs && r.uboPs && r.vbo && r.ibo && r.stage;
}

void Renderer::Impl::FlushStaging() {
    static const bool s_sync = debug::Value("gpu.sync.flush") != nullptr;
    if (s_sync) { Flush(6); return; }
    if (Submit()) o.flushReasons_[6]++;
    // Scan-out may already have submitted this set. Only skip rotation if nothing is in flight and there is no
    // staging space to reclaim.
    if (!ringSets[ringCur].last && !batchDraws && !stageOff) return;
    const uint32_t next = (ringCur + 1u) % kRingSets;
    RingSet& r = ringSets[next];
    if (!r.vbo && !AllocRingSet(r)) { // no memory for another set: fall back to waiting
        r = RingSet{};
        WaitFor(ringSets[ringCur].last);
        ringSets[ringCur].last = 0;
    } else {
        WaitFor(r.last);
        r.last = 0;
        ringCur = next;
        uboVs = r.uboVs; uboPs = r.uboPs; vbo = r.vbo; ibo = r.ibo; stage = r.stage;
    }
    uboOff = vboOff = iboOff = stageOff = 0;
    batchDraws = 0;
}

// ---- objects and their lifetime ------------------------------------------------------------------

void Renderer::Impl::Retire(Image* i) {
    std::lock_guard lock(graveLock);
    graveyard.push_back({batch ? batch->serial : lastSubmitted, i, nullptr});
}

void Renderer::Impl::Retire(Buffer* b) {
    std::lock_guard lock(graveLock);
    graveyard.push_back({batch ? batch->serial : lastSubmitted, nullptr, b});
}

void Renderer::Impl::Collect(bool all) {
    const uint64_t done = all ? UINT64_MAX : Completed();
    std::lock_guard lock(graveLock);
    while (!graveyard.empty() && graveyard.front().serial <= done) {
        Grave g = graveyard.front();
        graveyard.pop_front();
        if (Image* i = g.image) {
            for (VkImageView v : {i->view, i->srgbView, i->depthView, i->layerView})
                if (v) vkDestroyImageView(dev, v, nullptr);
            vmaDestroyImage(vma, i->image, i->alloc);
            delete i;
        }
        if (Buffer* b = g.buffer) {
            vmaDestroyBuffer(vma, b->buffer, b->alloc);
            delete b;
        }
    }
}

ImageRef Renderer::Impl::MakeImage(VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, uint32_t layers, uint32_t levels,
                                   VkImageViewType viewType, const VkComponentMapping* swizzle, uint32_t samples) {
    if (!w || !h) return nullptr;
    const bool depth = fmt == VK_FORMAT_D32_SFLOAT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT || fmt == VK_FORMAT_D24_UNORM_S8_UINT;
    const bool stencil = depth && fmt != VK_FORMAT_D32_SFLOAT;
    const bool rgba8 = fmt == VK_FORMAT_R8G8B8A8_UNORM;
    const VkFormat both[2] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
    VkImageFormatListCreateInfo fl{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    fl.viewFormatCount = 2;
    fl.pViewFormats = both;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    if (rgba8) { ici.pNext = &fl; ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT; }
    if (viewType == VK_IMAGE_VIEW_TYPE_CUBE) ici.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    // Multisampled depth drawn with the guest's sample positions.
    if (depth && samples > 1u && haveSampleLocs) ici.flags |= VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1};
    ici.mipLevels = std::max(levels, 1u);
    ici.arrayLayers = std::max(layers, 1u);
    ici.samples = VkSampleCountFlagBits(std::max(samples, 1u));
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    auto* img = new Image;
    if (vmaCreateImage(vma, &ici, &aci, &img->image, &img->alloc, nullptr) != VK_SUCCESS) {
        delete img;
        static uint32_t s_log = 0;
        if (s_log++ < 8) std::fprintf(stderr, "[VKR] no image %ux%u x%u format %d\n", w, h, layers, int(fmt));
        return nullptr;
    }
    img->format = fmt;
    img->width = w; img->height = h; img->layers = ici.arrayLayers; img->levels = ici.mipLevels;
    img->samples = ici.samples;
    img->viewType = viewType;
    img->aspect = depth ? (VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u)) : VK_IMAGE_ASPECT_COLOR_BIT;
    auto view = [&](VkFormat vf, VkImageViewType type, VkImageAspectFlags aspect, uint32_t nLayers) {
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = img->image;
        vci.viewType = type;
        vci.format = vf;
        if (swizzle) vci.components = *swizzle;
        vci.subresourceRange = {aspect, 0, img->levels, 0, nLayers};
        VkImageView v = VK_NULL_HANDLE;
        vkCreateImageView(dev, &vci, nullptr, &v);
        return v;
    };
    img->view = view(fmt, viewType, img->aspect, img->layers);
    if (rgba8) img->srgbView = view(VK_FORMAT_R8G8B8A8_SRGB, viewType, img->aspect, img->layers);
    if (stencil) img->depthView = view(fmt, viewType, VK_IMAGE_ASPECT_DEPTH_BIT, img->layers);
    if (viewType != VK_IMAGE_VIEW_TYPE_2D) img->layerView = view(fmt, VK_IMAGE_VIEW_TYPE_2D, img->aspect, 1);
    // GENERAL from the start: made ready before the batch that first uses it.
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img->image;
    b.subresourceRange = {img->aspect, 0, img->levels, 0, img->layers};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(Up(), &di);
    return ImageRef(img, [this](Image* i) { Retire(i); });
}

BufferRef Renderer::Impl::MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible, bool readback) {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = std::max<VkDeviceSize>(size, 16u);
    bci.usage = usage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (hostVisible)
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                                                 : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    auto* b = new Buffer;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(vma, &bci, &aci, &b->buffer, &b->alloc, &info) != VK_SUCCESS) {
        delete b;
        std::fprintf(stderr, "[VKR] no buffer of %llu bytes\n", (unsigned long long)size);
        return nullptr;
    }
    b->mapped = static_cast<uint8_t*>(info.pMappedData);
    b->size = bci.size;
    return BufferRef(b, [this](Buffer* x) { Retire(x); });
}

BufferRef Renderer::Impl::Stage(size_t bytes, VkDeviceSize& offset) {
    const size_t at = (stageOff + 15u) & ~size_t(15u);
    if (stage && at + bytes <= stage->size) {
        offset = at;
        stageOff = at + bytes;
        return stage;
    }
    offset = 0;
    return MakeBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true); // kept until the batch has run
}

void Renderer::Impl::Upload(VkCommandBuffer cmd, const ImageRef& img, const void* bytes, uint32_t w, uint32_t h, uint32_t rowBytes,
                            uint32_t level, uint32_t layer, uint32_t x, uint32_t y) {
    if (!img || !w || !h) return;
    // Block formats: rows of 4x4 blocks.
    const bool blocks = img->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && img->format <= VK_FORMAT_BC7_SRGB_BLOCK;
    const uint32_t rows = blocks ? (h + 3u) / 4u : h;
    const size_t size = size_t(rowBytes) * rows;
    VkDeviceSize off = 0;
    BufferRef buf = Stage(size, off);
    if (!buf) return;
    std::memcpy(buf->mapped + off, bytes, size);
    vmaFlushAllocation(vma, buf->alloc, off, size);
    // Rows are packed (rowBytes is w texels, or a row of whole blocks).
    VkBufferImageCopy c{};
    c.bufferOffset = off;
    c.imageSubresource = {img->aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT, level, layer, 1};
    c.imageOffset = {int32_t(x), int32_t(y), 0};
    c.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(cmd, buf->buffer, img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

void Renderer::Impl::UploadNew(const ImageRef& img, const void* bytes, uint32_t w, uint32_t h, uint32_t rowBytes, uint32_t level,
                               uint32_t layer, uint32_t x, uint32_t y) {
    Upload(Up(), img, bytes, w, h, rowBytes, level, layer, x, y);
}

void Renderer::Impl::UploadOrdered(const ImageRef& img, const void* bytes, uint32_t w, uint32_t h, uint32_t rowBytes, uint32_t level,
                                   uint32_t layer, uint32_t x, uint32_t y) {
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    Barrier(cmd);
    Upload(cmd, img, bytes, w, h, rowBytes, level, layer, x, y);
}

bool Renderer::Impl::ReadImage(const ImageRef& img, uint32_t w, uint32_t h, uint32_t texelBytes, std::vector<uint8_t>& out,
                               VkImageAspectFlags aspect) {
    if (!img) return false;
    const size_t bytes = size_t(w) * h * texelBytes;
    BufferRef buf = MakeBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true);
    if (!buf) return false;
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    Barrier(cmd);
    VkBufferImageCopy c{};
    c.imageSubresource = {aspect, 0, 0, 1};
    c.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cmd, img->image, VK_IMAGE_LAYOUT_GENERAL, buf->buffer, 1, &c);
    Flush(2);
    vmaInvalidateAllocation(vma, buf->alloc, 0, bytes);
    out.resize(bytes);
    std::memcpy(out.data(), buf->mapped, bytes);
    return true;
}

void Renderer::Impl::CopyImage(const ImageRef& src, uint32_t w, uint32_t h, const ImageRef& dst, uint32_t dstX, uint32_t dstLayer,
                               uint32_t dstLevel, uint32_t srcX) {
    if (!src || !dst || !w || !h) return;
    stCopies++;
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    Barrier(cmd);
    VkImageCopy c{};
    c.srcSubresource = {src->aspect, 0, 0, 1};
    c.srcOffset = {int32_t(srcX), 0, 0};
    c.dstSubresource = {dst->aspect, dstLevel, dstLayer, 1};
    c.dstOffset = {int32_t(dstX), 0, 0};
    c.extent = {w, h, 1};
    vkCmdCopyImage(cmd, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

void Renderer::Impl::CopyDepthPlane(const ImageRef& src, uint32_t w, uint32_t h, const ImageRef& dst, uint32_t layer) {
    if (!src || !dst) return;
    if (src->format == dst->format) { CopyImage(src, w, h, dst, 0, layer); return; }
    // A depth buffer with a stencil plane, copied to a depth-only image for sampling: images of different depth
    // formats are copied only by way of a buffer (the depth plane of D32_SFLOAT_S8_UINT is four bytes a texel).
    const size_t bytes = size_t(w) * h * 4u;
    if (!depthStage || depthStage->size < bytes) depthStage = MakeBuffer(bytes, 0, false); // the old one lives until its batch has run
    if (!depthStage) return;
    stCopies++;
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    Barrier(cmd);
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    c.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cmd, src->image, VK_IMAGE_LAYOUT_GENERAL, depthStage->buffer, 1, &c);
    Barrier(cmd);
    c.imageSubresource.baseArrayLayer = layer;
    vkCmdCopyBufferToImage(cmd, depthStage->buffer, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

void Renderer::Impl::GenerateMips(const ImageRef& img) {
    if (!img || img->levels < 2) return;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vk->physical, img->format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) return;
    const VkFilter filter = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    stMips++;
    EndEncoder();
    VkCommandBuffer cmd = Cmd();
    for (uint32_t l = 1; l < img->levels; l++) {
        Barrier(cmd);
        VkImageBlit b{};
        b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l - 1u, 0, img->layers};
        b.srcOffsets[1] = {int32_t(std::max(1u, img->width >> (l - 1u))), int32_t(std::max(1u, img->height >> (l - 1u))), 1};
        b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, img->layers};
        b.dstOffsets[1] = {int32_t(std::max(1u, img->width >> l)), int32_t(std::max(1u, img->height >> l)), 1};
        vkCmdBlitImage(cmd, img->image, VK_IMAGE_LAYOUT_GENERAL, img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, filter);
    }
}

// ---- samplers ------------------------------------------------------------------------------------

VkSampler Renderer::Impl::GuestSampler(const console::RegFile& regs, uint32_t base) {
    const uint32_t word0 = RegGet(regs, base);
    const uint32_t word1 = RegGet(regs, base + 4u);
    const uint64_t key = (uint64_t(word1) << 32) | (word0 & 0x3E7E3Fu); // clamp x (0-2), clamp y (3-5), mag (9-11), min (12-14), mip (17-18), max aniso (19-21)
    auto it = samplerCache.find(key);
    if (it != samplerCache.end()) return it->second;
    auto addr = [&](uint32_t c) {
        switch (c) {
        case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 3: case 5: case 7: return haveMirrorClamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
    };
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.addressModeU = addr(word0 & 7u);
    sci.addressModeV = addr((word0 >> 3) & 7u);
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.magFilter = ((word0 >> 9) & 7u) == 0u ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    sci.minFilter = ((word0 >> 12) & 7u) == 0u ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    // MIP_FILTER: 0 = base level only, 1 = nearest level, 2 = blend two levels
    const uint32_t mip = (word0 >> 17) & 3u;
    sci.mipmapMode = mip == 2u ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.minLod = 0.0f;
    sci.maxLod = 0.0f;
    // SQ_TEX_SAMPLER_WORD1 stores two unsigned 4.6 clamps and a signed 6.6 bias.
    if (mip) {
        sci.minLod = float(word1 & 1023u) / 64.0f;
        sci.maxLod = std::max(sci.minLod, float((word1 >> 10) & 1023u) / 64.0f);
        const float lim = vk->properties.limits.maxSamplerLodBias;
        sci.mipLodBias = std::clamp(float(int32_t(word1) >> 20) / 64.0f, -lim, lim);
    }
    // Anisotropic min/mag filters (values 2 and 3) take their sample count from MAX_ANISO_RATIO (1 << n).
    if (haveAniso && (((word0 >> 9) & 7u) >= 2u || ((word0 >> 12) & 7u) >= 2u)) {
        const float n = std::min({16.0f, float(1u << ((word0 >> 19) & 7u)), vk->properties.limits.maxSamplerAnisotropy});
        if (n > 1.0f) { sci.anisotropyEnable = VK_TRUE; sci.maxAnisotropy = n; }
    }
    VkSampler st = VK_NULL_HANDLE;
    if (vkCreateSampler(dev, &sci, nullptr, &st) != VK_SUCCESS) st = linearSampler;
    samplerCache.emplace(key, st);
    return st;
}

// ---- set-up ----------------------------------------------------------------------------------------

bool Renderer::Impl::Init() {
    vk = vk::Get();
    if (!vk) return false;
    dev = vk->device;
    haveBc = vk->features.textureCompressionBC;
    haveLogicOp = vk->features.logicOp;
    haveDualSource = vk->features.dualSrcBlend;
    haveAniso = vk->features.samplerAnisotropy;
    if (vk->sampleLocations)
        cmdSetSampleLocations = reinterpret_cast<PFN_vkCmdSetSampleLocationsEXT>(vkGetDeviceProcAddr(dev, "vkCmdSetSampleLocationsEXT"));
    haveSampleLocs = cmdSetSampleLocations != nullptr;
    haveMirrorClamp = vk->mirrorClampToEdge;
    haveFullIndex = vk->features.fullDrawIndexUint32;
    bufferAlign = std::max<VkDeviceSize>(256u, vk->properties.limits.minStorageBufferOffsetAlignment);
    {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(vk->physical, VK_FORMAT_R32G32B32A32_SFLOAT, &fp);
        float32Filter = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        vkGetPhysicalDeviceFormatProperties(vk->physical, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
            depthStencilFormat = VK_FORMAT_D24_UNORM_S8_UINT;
            std::printf("[VKR] NOT DONE: this GPU has no 32-bit float depth with stencil; 24-bit depth is used where the guest has stencil\n");
        }
    }

    VmaAllocatorCreateInfo ai{};
    ai.vulkanApiVersion = VK_API_VERSION_1_3;
    ai.physicalDevice = vk->physical;
    ai.device = dev;
    ai.instance = vk->instance;
    if (vmaCreateAllocator(&ai, &vma) != VK_SUCCESS) return false;

    VkSemaphoreTypeCreateInfo sti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    sti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    sci.pNext = &sti;
    if (vkCreateSemaphore(dev, &sci, nullptr, &timeline) != VK_SUCCESS) return false;

    VkSamplerCreateInfo smp{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    smp.magFilter = smp.minFilter = VK_FILTER_LINEAR;
    smp.addressModeU = smp.addressModeV = smp.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    vkCreateSampler(dev, &smp, nullptr, &linearSampler);
    smp.magFilter = smp.minFilter = VK_FILTER_NEAREST;
    vkCreateSampler(dev, &smp, nullptr, &nearestSampler);
    smp.magFilter = smp.minFilter = VK_FILTER_LINEAR;
    smp.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    smp.maxLod = VK_LOD_CLAMP_NONE;
    vkCreateSampler(dev, &smp, nullptr, &atlasSampler);

    // The draws' descriptor set (see vk_renderer_impl.h for the binding numbers).
    {
        std::vector<VkDescriptorSetLayoutBinding> b;
        const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        for (uint32_t i = 0; i < 4; i++) b.push_back({i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, both, nullptr});
        if (!haveLogicOp) b.push_back({kBindRop, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
        for (uint32_t i = kBindTex2D; i < kBindSampler; i++) b.push_back({i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, both, nullptr});
        for (uint32_t i = kBindSampler; i < kBindVsTex; i++) b.push_back({i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, both, nullptr});
        for (uint32_t i = kBindVsTex; i < kBindVsSampler; i++) b.push_back({i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, both, nullptr});
        for (uint32_t i = kBindVsSampler; i < kBindVin; i++) b.push_back({i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, both, nullptr});
        for (uint32_t i = kBindVin; i < kBindCount; i++)
            b.push_back({i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dli.bindingCount = uint32_t(b.size());
        dli.pBindings = b.data();
        if (vkCreateDescriptorSetLayout(dev, &dli, nullptr, &setLayout) != VK_SUCCESS) return false;
        // Push constants: GeometryParams (shader.h), for the geometry stage's and stream-out's programs.
        const VkPushConstantRange pc{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT, 0, uint32_t(sizeof(GeometryParams))};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &setLayout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pc;
        if (vkCreatePipelineLayout(dev, &pli, nullptr, &pipeLayout) != VK_SUCCESS) return false;
    }
    LoadPipelineCache();

    // The scaled copy.
    {
        VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dli.bindingCount = 1;
        dli.pBindings = &b;
        vkCreateDescriptorSetLayout(dev, &dli, nullptr, &blitSetLayout);
        VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &blitSetLayout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &range;
        vkCreatePipelineLayout(dev, &pli, nullptr, &blitLayout);
        std::string err;
        const auto vs = vk::CompileGlsl(VK_SHADER_STAGE_VERTEX_BIT, kBlitVertex, "blit.vert", &err);
        const auto fs = vk::CompileGlsl(VK_SHADER_STAGE_FRAGMENT_BIT, kBlitFragment, "blit.frag", &err);
        if (vs.empty() || fs.empty()) { std::fprintf(stderr, "[VKR] blit shader: %s\n", err.c_str()); return false; }
        VkShaderModule vm = vk::MakeShader(dev, vs), fm = vk::MakeShader(dev, fs);
        for (uint32_t k : {0u, 1u, 4u}) {
            VkPipelineShaderStageCreateInfo st[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
            st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vm; st[0].pName = "main";
            st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fm; st[1].pName = "main";
            VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = vp.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineColorBlendAttachmentState ca{};
            ca.colorWriteMask = 0xFu;
            VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cb.attachmentCount = 1;
            cb.pAttachments = &ca;
            const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            ds.dynamicStateCount = 2;
            ds.pDynamicStates = dyn;
            const VkFormat cf = RtFormat(k);
            VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            ri.colorAttachmentCount = 1;
            ri.pColorAttachmentFormats = &cf;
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
            gp.pDynamicState = &ds;
            gp.layout = blitLayout;
            if (vkCreateGraphicsPipelines(dev, pipelineCache, 1, &gp, nullptr, &blitPipe[k]) != VK_SUCCESS) return false;
        }
        vkDestroyShaderModule(dev, vm, nullptr);
        vkDestroyShaderModule(dev, fm, nullptr);
    }

    AllocRingSet(ringSets[0]);
    uboVs = ringSets[0].uboVs; uboPs = ringSets[0].uboPs; vbo = ringSets[0].vbo; ibo = ringSets[0].ibo; stage = ringSets[0].stage;
    if (!uboVs || !uboPs || !vbo || !ibo || !stage) return false;

    // 1x1 white textures for unused slots
    const uint32_t white[6] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    dummyTex.tex = MakeImage(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT);
    dummyCube = MakeImage(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT, 6, 1, VK_IMAGE_VIEW_TYPE_CUBE);
    dummyArr = MakeImage(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT, 1, 1, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    if (!dummyTex.tex || !dummyCube || !dummyArr) return false;
    dummyTex.width = dummyTex.height = 1;
    UploadNew(dummyTex.tex, white, 1, 1, 4);
    UploadNew(dummyArr, white, 1, 1, 4);
    for (uint32_t f = 0; f < 6u; f++) UploadNew(dummyCube, white, 1, 1, 4, 0, f);
    Flush(0);

    {
        const auto& l = vk->properties.limits;
        sampleCounts = l.framebufferColorSampleCounts & l.framebufferDepthSampleCounts & l.framebufferStencilSampleCounts;
    }
    std::printf("[VKR] Latte R700 renderer on %s\n", vk->properties.deviceName);
    return true;
}

Renderer::Impl::~Impl() {
    if (!dev) return;
    EndEncoder();
    if (batch) Submit();
    vkDeviceWaitIdle(dev);
    SavePipelineCache();
    // Drop every reference, then free what they held.
    rtCache.clear(); latestRtByBase.clear(); depthBufs.clear(); msDepths.clear(); depthOnlyRts.clear(); uploads.clear(); aliasCache.clear();
    arrayCache.clear(); meshCache.clear(); scanSets.clear(); intWrites.clear();
    geoRing1 = geoRing2 = geoList = soRecords = nullptr;
    soNoRt = RenderTarget{};
    for (auto& r : ringSets) r = RingSet{};
    uboVs = uboPs = vbo = ibo = stage = depthStage = nullptr;
    for (auto& r : readback) r.buf = nullptr;
    dummyTex = {}; dummyCube = dummyArr = nullptr;
    Collect(true);
    for (Slot& s : slots) {
        for (VkDescriptorPool p : s.descriptors) vkDestroyDescriptorPool(dev, p, nullptr);
        vkDestroyCommandPool(dev, s.pool, nullptr);
    }
    for (auto& [k, p] : pipeCache) if (p) vkDestroyPipeline(dev, p, nullptr);
    for (auto& [k, p] : computePipes) if (p) vkDestroyPipeline(dev, p, nullptr);
    for (VkPipeline p : blitPipe) if (p) vkDestroyPipeline(dev, p, nullptr);
    for (auto& [k, p] : msFillPipes) if (p) vkDestroyPipeline(dev, p, nullptr);
    for (VkShaderModule m : {msFillVs, msFillColour, msFillDepth}) if (m) vkDestroyShaderModule(dev, m, nullptr);
    for (auto& [k, m] : sourceModules) if (m) vkDestroyShaderModule(dev, m, nullptr);
    for (auto& [k, s] : samplerCache) if (s != linearSampler) vkDestroySampler(dev, s, nullptr);
    for (VkSampler s : {linearSampler, nearestSampler, atlasSampler}) if (s) vkDestroySampler(dev, s, nullptr);
    if (pipelineCache) vkDestroyPipelineCache(dev, pipelineCache, nullptr);
    if (pipeLayout) vkDestroyPipelineLayout(dev, pipeLayout, nullptr);
    if (blitLayout) vkDestroyPipelineLayout(dev, blitLayout, nullptr);
    if (setLayout) vkDestroyDescriptorSetLayout(dev, setLayout, nullptr);
    if (blitSetLayout) vkDestroyDescriptorSetLayout(dev, blitSetLayout, nullptr);
    if (timeline) vkDestroySemaphore(dev, timeline, nullptr);
    if (vma) vmaDestroyAllocator(vma);
}

void Renderer::Impl::EvictOldestMesh() {
    auto it = meshCache.find(meshOrder.front());
    meshBytes -= it->second.bytes;
    meshCache.erase(it);
    meshOrder.pop_front();
}

// ---- scan-out ------------------------------------------------------------------------------------

vk::ScanImage* Renderer::Impl::ScanoutTexture(uint32_t cb0Base) {
    RenderTarget* latest = LatestRt(cb0Base);
    if (!latest || !latest->resident || !latest->dirtyGpu || latest->sliced || !latest->color) return nullptr;
    const uint64_t key = (uint64_t(cb0Base) << 32) | (uint64_t(latest->width) << 16) | latest->height | (uint64_t(latest->fmtKind) << 29);
    ScanSet& set = scanSets[key];
    const uint32_t i = set.next;
    if (!set.images[i]) {
        set.images[i] = MakeImage(latest->color->format, latest->width, latest->height, VK_IMAGE_USAGE_SAMPLED_BIT);
        if (!set.images[i]) return nullptr;
        set.scan[i] = {set.images[i]->image, set.images[i]->view, latest->width, latest->height};
    }
    CopyImage(latest->color, latest->width, latest->height, set.images[i]);
    Submit();
    set.next = (i + 1u) % 4u;
    return &set.scan[i];
}

// ---- the public interface ------------------------------------------------------------------------

Renderer::Renderer() = default;

Renderer::~Renderer() {
    delete impl_;
    impl_ = nullptr;
}

bool Renderer::Init() {
    if (ready_ || initFailed_) return ready_;
    if (!impl_) impl_ = new Impl(*this);
    ready_ = impl_->Init();
    if (!ready_) {
        initFailed_ = true; // do not retry on every draw
        std::fprintf(stderr, "[VKR] Vulkan renderer could not start: draws are skipped\n");
    }
    return ready_;
}

void Renderer::SubmitFrame() {
    if (!ready_) return;
    impl_->frameEpoch++;
    impl_->FlushStaging();
}

void Renderer::FlushBatch(int reason) {
    if (!ready_) return;
    impl_->Flush(reason);
}

bool Renderer::ExecuteDraw(console::Bus& bus, const R700DrawState& state) {
    if (!ready_ && !Init()) return false;
    return impl_->ExecuteDraw(bus, state);
}

void* Renderer::ScanoutTexture(uint32_t cb0Base) {
    if (!ready_ || cb0Base == 0) return nullptr;
    return impl_->ScanoutTexture(cb0Base);
}

void Renderer::ResolveDeferredWrites(console::Bus& bus) {
    if (!impl_ || impl_->intWrites.empty()) return;
    impl_->ResolveIntWrites(bus);
}

void Renderer::FlushRenderTarget(console::Bus& bus, uint32_t cb0Base) {
    if (!ready_ || cb0Base == 0) return;
    impl_->FlushRenderTarget(bus, cb0Base);
}

bool Renderer::ReadRenderTargetRgba8(uint32_t cb0Base, uint32_t w, uint32_t h, std::vector<uint8_t>& out, bool allowAsync) {
    if (!ready_ || cb0Base == 0 || w == 0 || h == 0) return false;
    return impl_->ReadRenderTargetRgba8(cb0Base, w, h, out, allowAsync);
}

bool Renderer::GpuClear(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, bool srgb, const float rgba[4]) {
    if (!ready_ && !Init()) return false;
    return impl_->GpuClear(cb0Base, width, height, pitch, cb0Format, srgb, rgba);
}

bool Renderer::GpuClearDepth(uint32_t cb0Base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t cb0Format, float depth, uint32_t dbBase,
                             bool dbStencil, int stencil, bool clearDepth) {
    if (!ready_ && !Init()) return false;
    return impl_->GpuClearDepth(cb0Base, width, height, pitch, cb0Format, depth, dbBase, dbStencil, stencil, clearDepth);
}

bool Renderer::GpuBlit(uint32_t dstBase, uint32_t dstW, uint32_t dstH, uint32_t dstPitch, uint32_t dstFormat,
                       uint32_t srcBase, uint32_t srcW, uint32_t srcH, bool resolve, uint32_t rectW, uint32_t rectH) {
    if (!ready_) return false;
    return impl_->GpuBlit(dstBase, dstW, dstH, dstPitch, dstFormat, srcBase, srcW, srcH, resolve, rectW, rectH);
}

void Renderer::InvalidateRenderTarget(uint32_t cb0Base) {
    if (!ready_) return;
    for (auto& [k, rt] : impl_->rtCache) {
        if (rt.cb0Base == cb0Base) { rt.resident = false; rt.dirtyGpu = false; }
    }
}

void Renderer::SyncTextureCache(uint32_t base, uint64_t bytes) {
    if (!ready_ || !bytes) return;
    // Force the next sample of each upload in range to check guest memory.
    // Targeted GX2Invalidate calls reset every texture in range immediately. Global full-memory
    // SURFACE_SYNC barriers (>= 256 MiB, emitted by GX2Flush every frame) still re-check linear,
    // 8-bit (font glyph atlas) and newly uploaded textures immediately, while allowing already-verified
    // static tiled textures to keep their exponential backoff.
    auto& uploads = impl_->uploads;
    const bool globalSync = bytes >= 0x10000000ull;
    bool touched = false;
    for (auto it = uploads.lower_bound(base); it != uploads.end() && it->first < base + bytes; ++it) {
        for (auto& [view, texture] : it->second) {
            if (globalSync && view[4] >= 2u && view[6] != 1u && texture.unchangedStreak >= 2u) continue;
            texture.lastHashDraw = drawsExecuted_ - 256u;
            texture.lastHashFrame = ~0ull;
            texture.unchangedStreak = 0;
            touched = true;
        }
    }
    if (touched) impl_->texFastEpoch++;
}

void Renderer::NotifyColorBufferWritten(uint32_t cb0Base, uint32_t ramPitch, uint32_t ramHeight) {
    if (!cb0Base) return;
    if (ramPitch) ramSurfaces_[cb0Base] = {ramPitch, ramHeight};
    else if (!ramSurfaces_.empty()) ramSurfaces_.erase(cb0Base);
    if (!ready_) return;
    // Recorded draws keep their images until their batch has run (Retire).
    if (impl_->uploads.erase(cb0Base)) impl_->texFastEpoch++;
}

} // namespace host
