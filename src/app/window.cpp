// The view: a Qt window (QWindow) whose picture is drawn with Vulkan (host/gpu/vk_context.h): the two screens on
// a dark stage with rounded corners, the television above the GamePad's screen. The main window embeds it and
// gives it the keys (app/gui/main_window.cpp); the pointer and touches it takes itself.
//
// Frames come from the machine's thread (Present), as pixels or as the renderer's picture of a scan-out target
// (host::vk::ScanImage), and are kept here; the main thread uploads and draws them in PumpEvents, so everything
// Vulkan does for the window happens on one thread. The display controller's overlay plane and its blend with the
// primary plane are done in the screen shader for the renderer's pictures (as Screens does on the CPU for pixels).
#include "app/window.h"
#include "console/usb_keyboard.h"
#include "gamepad/buttons.h"
#include "host/gpu/vk_context.h"
#include "host/osd.h"
#include "remote/wii_remote.h"
#include <QCoreApplication>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QExposeEvent>
#include <QGuiApplication>
#include <QImage>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPlatformSurfaceEvent>
#include <QPointer>
#include <QUrl>
#include <QWindow>
#include <QtGui/qtguiglobal.h>
#if QT_CONFIG(vulkan)
#include <QVulkanInstance>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif
#include <SDL3/SDL_scancode.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <vector>

namespace app {

namespace {

#define VWU_PUSH "layout(push_constant) uniform P { vec4 rect; vec2 visible; vec2 texSize; vec2 size; float radius; float opacity; " \
                 "uint flags; uint alphaControl; vec2 ovlVisible; vec2 ovlTexSize; float grph; float ovl; } p;\n"
constexpr const char* kVertex = "#version 450\n" VWU_PUSH R"(
layout(location = 0) out vec2 uv;
void main() {
    vec2 q = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    uv = q;
    gl_Position = vec4(p.rect.xy + q * p.rect.zw, 0.0, 1.0);
}
)";

// A screen with rounded corners. Texel centres are clamped so linear filtering cannot blend in padding at the edges.
// flags: 1 = dark (switched off), 2 = the overlay plane is on, 4 = it has a picture (else it is black),
// 8 = the on-screen display: the texture as it is (premultiplied), no corners.
// The blend is the display controller's (D*OVL_ALPHA_CONTROL: mode in bits 0-1, premultiplied bit 8, inverted
// bit 16; D*GRPH_ALPHA and D*OVL_ALPHA as grph and ovl), as Screens does it on the CPU.
constexpr const char* kFragment = "#version 450\n" VWU_PUSH R"(
layout(set = 0, binding = 0) uniform sampler2D screen;
layout(set = 0, binding = 1) uniform sampler2D overlay;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;
float rounded(vec2 q, vec2 size, float r) {
    vec2 d = abs(q - size * 0.5) - (size * 0.5 - r);
    return length(max(d, 0.0)) + min(max(d.x, d.y), 0.0) - r;
}
void main() {
    if ((p.flags & 8u) != 0u) {
        colour = texture(screen, clamp(uv * p.visible, vec2(0.5), p.visible - 0.5) / p.texSize) * p.opacity;
        return;
    }
    vec3 c = vec3(0.0);
    if ((p.flags & 1u) == 0u) {
        vec2 at = clamp(uv * p.visible, vec2(0.5), p.visible - 0.5);
        vec4 g = texture(screen, at / p.texSize);
        c = g.rgb;
        if ((p.flags & 2u) != 0u) {
            vec4 o = vec4(0.0);
            if ((p.flags & 4u) != 0u) o = texture(overlay, clamp(uv * p.ovlVisible, vec2(0.5), p.ovlVisible - 0.5) / p.ovlTexSize);
            float wg = p.grph, wo = p.ovl;
            uint mode = p.alphaControl & 3u;
            bool premult = (p.alphaControl & 0x100u) != 0u, inv = (p.alphaControl & 0x10000u) != 0u;
            if (mode == 1u) { float a = inv ? 1.0 - g.a : g.a; wg = premult ? 1.0 : a; wo = 1.0 - a; }
            else if (mode == 3u) { float a = inv ? 1.0 - o.a : o.a; wo = premult ? 1.0 : a; wg = 1.0 - a; }
            c = min(vec3(1.0), g.rgb * wg + o.rgb * wo);
        }
    }
    float a = clamp(0.5 - rounded(uv * p.size, p.size, p.radius), 0.0, 1.0) * p.opacity;
    colour = vec4(c * a, a);
}
)";

struct Push {
    float rect[4];
    float visible[2], texSize[2], size[2];
    float radius, opacity;
    uint32_t flags, alphaControl;
    float ovlVisible[2], ovlTexSize[2];
    float grph, ovl;
};
static_assert(sizeof(Push) == 80);

constexpr double kTvW = 1280, kTvH = 720, kPadW = gamepad::kScreenWidth, kPadH = gamepad::kScreenHeight;
constexpr uint32_t kTexW = 1280, kTexH = 720;     // the largest screen
constexpr double kMargin = 12, kGap = 12, kRadius = 12;
constexpr float kStage[3] = {0.075f, 0.078f, 0.086f};
constexpr int kFrames = 2;
constexpr uint32_t kOsdW = 1024, kOsdH = 384;      // the on-screen display's texture, in pixels
constexpr VkDeviceSize kOsdAt = VkDeviceSize(kTexW) * kTexH * 4 * 2;   // its place in the staging buffer

struct Rect { double x = 0, y = 0, w = 0, h = 0; };
struct Layout { Rect tv, pad; };

void StageSize(ViewMode mode, double& w, double& h) {
    if (mode == ViewMode::Tv) { w = kTvW; h = kTvH; }
    else if (mode == ViewMode::GamePad) { w = kPadW; h = kPadH; }
    else { w = kTvW; h = kTvH + kPadH; }
}

double Gap(ViewMode mode) { return mode == ViewMode::Both ? kGap : 0; }

// In full screen (immersion 1) the margins go and the screens meet the display's edges.
Layout Fit(ViewMode mode, double w, double h, double immersion) {
    double sw, sh;
    StageSize(mode, sw, sh);
    const double margin = kMargin * (1 - immersion), gap = Gap(mode);
    const double aw = std::max(1.0, w - 2 * margin), ah = std::max(1.0, h - 2 * margin - gap);
    const double k = std::min(aw / sw, ah / sh);
    const double ox = margin + (aw - sw * k) / 2, oy = margin + (ah - sh * k) / 2;
    Layout l;
    if (mode == ViewMode::Tv) l.tv = {ox, oy, kTvW * k, kTvH * k};
    if (mode == ViewMode::GamePad) l.pad = {ox, oy, kPadW * k, kPadH * k};
    if (mode == ViewMode::Both) {
        l.tv = {ox, oy, kTvW * k, kTvH * k};
        l.pad = {ox + (kTvW - kPadW) / 2 * k, oy + kTvH * k + gap, kPadW * k, kPadH * k};
    }
    return l;
}

bool Inside(const Rect& r, double x, double y) { return r.w > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

} // namespace

class ScreenView;

struct Window::Impl {
    Window* owner = nullptr;
    ScreenView* view = nullptr;
    QPointer<QWindow> viewAlive;   // null once the main window's container has deleted the view
#if QT_CONFIG(vulkan)
    QVulkanInstance qvk;
#endif
    host::vk::Context* vk = nullptr;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D extent{};
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkSemaphore> rendered;   // one per swapchain image
    bool rebuild = true;
    bool grabbable = false;              // the swapchain's images can be copied from

    VkCommandPool pool = VK_NULL_HANDLE;
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    bool deviceReady = false;            // the objects that do not depend on the surface
    bool failed = false;                 // no surface or pipeline could be made: nothing is drawn

    struct Texture {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        uint64_t serial = 0;             // the picture it holds
    };
    struct Frame {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence done = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;
        Texture screens[2];              // television, GamePad
        Texture osd;                     // the on-screen display (kOsdW x kOsdH)
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        uint8_t* mapped = nullptr;
    } frames[kFrames];
    int frame = 0;

    // The newest picture of each screen, from Present.
    std::mutex presentLock;
    struct Picture {
        std::vector<uint8_t> pixels = std::vector<uint8_t>(size_t(kTexW) * kTexH * 4, 0);
        uint32_t width = 1, height = 1;
        bool off = true;
        uint64_t serial = 0;
        // The renderer's picture (pixels unused), with the overlay plane and the blend.
        const host::vk::ScanImage* scan = nullptr;
        const host::vk::ScanImage* ovl = nullptr;
        uint32_t ovlWidth = 0, ovlHeight = 0, alphaControl = 2;
        float grph = 1, ovlScale = 0;
        bool ovlEnabled = false;
    } pictures[2];
    std::atomic<bool> fresh{true};      // something to draw

    ViewMode mode = ViewMode::Both;
    Layout layout;
    bool fullScreen = false;
    std::atomic<bool> visible{false};
    bool capturing = false;
    std::function<void(bool)> fullScreenHook;
    std::vector<std::string> dropped;

    // The pointer, from the view's events (points from the view's top left).
    double mx = 0, my = 0;
    bool inside = false, left = false, right = false;

    // A read-back of the next frame (Grab).
    bool grab = false;
    QImage* grabbed = nullptr;

    // The on-screen display: a statistics line and notices, painted by Qt into a picture that is drawn over the
    // first screen shown. Main thread only.
    struct OsdNote {
        QString text;
        std::chrono::steady_clock::time_point until;
    };
    bool osdStats = false, osdNotices = true;
    std::vector<OsdNote> osdNotes;
    uint32_t osdShaders = 0, osdPipelines = 0;           // the counters as last seen
    uint32_t osdShaderRun = 0, osdPipelineRun = 0;       // counted since the notice came up
    std::chrono::steady_clock::time_point osdShaderUntil{}, osdPipelineUntil{};
    QString osdText;                                     // what the picture shows
    QImage osdImage;                                     // RGBA, premultiplied; null when there is nothing to show
    uint64_t osdSerial = 0;
    float osdOpacity = 1;
    void UpdateOsd();

    bool InitDevice();
    bool InitSurface();
    bool MakeSwapchain();
    void DropSwapchain();
    void Measure();
    void Draw();
    void Destroy();
};

// The view: a window of Qt's whose surface is Vulkan's. Its events: exposure and size (the swapchain), the pointer,
// and files dropped on it.
class ScreenView final : public QWindow {
public:
    explicit ScreenView(Window::Impl* impl) : impl_(impl) {
#if QT_CONFIG(vulkan)
        setSurfaceType(QSurface::VulkanSurface);
        setVulkanInstance(&impl->qvk);
#else
        setSurfaceType(QSurface::RasterSurface);
#endif
    }

protected:
    bool event(QEvent* e) override {
        auto& a = *impl_;
        switch (e->type()) {
#if defined(__APPLE__)
        // Cocoa can send Expose for the layer commit of our own presentation.
        // Marking every such event fresh makes Tick draw again indefinitely,
        // waiting for a Metal drawable while holding the renderer's queue lock.
        // Redraw on becoming visible. Present, resize and scale changes dirty
        // the view independently, including when the GamePad updates alone.
        case QEvent::Expose: {
            const bool wasVisible = a.visible.load();
            a.Measure();
            if (!wasVisible && a.visible.load()) a.fresh.store(true);
            break;
        }
        case QEvent::Resize:
        case QEvent::DevicePixelRatioChange:
            a.rebuild = true;
            a.Measure();
            a.fresh.store(true);
            break;
#else
        case QEvent::Expose:
            a.Measure();
            a.fresh.store(true);
            if (isExposed()) a.Draw();
            break;
        case QEvent::Resize:
        case QEvent::DevicePixelRatioChange: {
            const double dpr = devicePixelRatio();
            const uint32_t pw = uint32_t(std::lround(width() * dpr));
            const uint32_t ph = uint32_t(std::lround(height() * dpr));
            if (pw != a.extent.width || ph != a.extent.height) a.rebuild = true;
            a.Measure();
            a.fresh.store(true);
            if (isExposed()) a.Draw();      // at once, so a resize never shows a stretched or empty frame
            break;
        }
#endif
        case QEvent::PlatformSurface:
            if (static_cast<QPlatformSurfaceEvent*>(e)->surfaceEventType() == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed) {
                // The surface goes with the platform window: the swapchain first.
                a.DropSwapchain();
                a.surface = VK_NULL_HANDLE;
                a.visible.store(false);
            }
            break;
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonRelease:
        case QEvent::MouseMove: {
            auto* m = static_cast<QMouseEvent*>(e);
            a.mx = m->position().x();
            a.my = m->position().y();
            a.inside = true;
            a.left = (m->buttons() & Qt::LeftButton) != 0;
            a.right = (m->buttons() & Qt::RightButton) != 0;
            return true;
        }
        case QEvent::Enter:
            a.inside = true;
            break;
        case QEvent::Leave:
            a.inside = false;
            break;
        case QEvent::DragEnter:
        case QEvent::DragMove: {
            auto* d = static_cast<QDropEvent*>(e);
            if (d->mimeData()->hasUrls()) { d->acceptProposedAction(); return true; }
            break;
        }
        case QEvent::Drop: {
            auto* d = static_cast<QDropEvent*>(e);
            for (const QUrl& url : d->mimeData()->urls())
                if (url.isLocalFile()) a.dropped.push_back(url.toLocalFile().toStdString());
            d->acceptProposedAction();
            return true;
        }
        default:
            break;
        }
        return QWindow::event(e);
    }

private:
    Window::Impl* impl_;
};

bool Window::Impl::InitDevice() {
    vk = host::vk::Get();
    if (!vk || !vk->swapchain) { std::fprintf(stderr, "[WINDOW] no Vulkan device that can show a window\n"); return false; }
    VkDevice d = vk->device;

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = vk->queueFamily;
    vkCreateCommandPool(d, &pci, nullptr, &pool);

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    vkCreateSampler(d, &sci, nullptr, &sampler);

    // The screen's picture and the overlay plane's.
    const VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                               {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 2;
    dli.pBindings = b;
    vkCreateDescriptorSetLayout(d, &dli, nullptr, &setLayout);
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6 * kFrames};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 3 * kFrames;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &size;
    vkCreateDescriptorPool(d, &dpi, nullptr, &descriptors);

    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &setLayout;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    vkCreatePipelineLayout(d, &pli, nullptr, &pipeLayout);

    for (Frame& f : frames) {
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        vkAllocateCommandBuffers(d, &cai, &f.cmd);
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(d, &fci, nullptr, &f.done);
        VkSemaphoreCreateInfo sei{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(d, &sei, nullptr, &f.acquired);
        const VkDeviceSize bytes = kOsdAt + VkDeviceSize(kOsdW) * kOsdH * 4;
        if (!vk->MakeBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, f.staging, f.stagingMemory))
            return false;
        vkMapMemory(d, f.stagingMemory, 0, bytes, 0, reinterpret_cast<void**>(&f.mapped));
        for (Texture* tp : {&f.screens[0], &f.screens[1], &f.osd}) {
            Texture& t = *tp;
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = tp == &f.osd ? VkExtent3D{kOsdW, kOsdH, 1} : VkExtent3D{kTexW, kTexH, 1};
            ici.mipLevels = ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            if (!vk->MakeImage(ici, t.image, t.memory)) return false;
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = t.image;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = ici.format;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCreateImageView(d, &vci, nullptr, &t.view);
            VkDescriptorSetAllocateInfo sai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            sai.descriptorPool = descriptors;
            sai.descriptorSetCount = 1;
            sai.pSetLayouts = &setLayout;
            vkAllocateDescriptorSets(d, &sai, &t.set);
        }
    }

    // Every texture starts black and ready to be sampled.
    {
        VkCommandBuffer cmd = frames[0].cmd;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);
        for (Frame& f : frames)
            for (Texture* tp : {&f.screens[0], &f.screens[1], &f.osd}) {
                Texture& t = *tp;
                VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                b.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
                b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = t.image;
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di.imageMemoryBarrierCount = 1;
                di.pImageMemoryBarriers = &b;
                vkCmdPipelineBarrier2(cmd, &di);
                const VkClearColorValue black{{0, 0, 0, 1}};
                vkCmdClearColorImage(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &b.subresourceRange);
                b.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
                b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                b.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                vkCmdPipelineBarrier2(cmd, &di);
            }
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        std::lock_guard lock(vk->queueLock);
        vkQueueSubmit(vk->queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(vk->queue);
    }
    deviceReady = true;
    return true;
}

// The surface of the view's platform window (made once it is shown), and the pipeline, whose format is the surface's.
bool Window::Impl::InitSurface() {
    if (surface) return pipeline != VK_NULL_HANDLE;
    if (failed || !deviceReady || !view || !view->handle()) return false;
#if QT_CONFIG(vulkan)
    surface = QVulkanInstance::surfaceForWindow(view);
#elif defined(_WIN32)
    VkWin32SurfaceCreateInfoKHR wci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    wci.hinstance = GetModuleHandleW(nullptr);
    wci.hwnd = reinterpret_cast<HWND>(view->winId());
    auto create = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(vkGetInstanceProcAddr(vk->instance, "vkCreateWin32SurfaceKHR"));
    if (!create || create(vk->instance, &wci, nullptr, &surface) != VK_SUCCESS) surface = VK_NULL_HANDLE;
#endif
    if (!surface) { std::fprintf(stderr, "[WINDOW] no Vulkan surface for the view yet\n"); return false; }
    VkBool32 supported = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(vk->physical, vk->queueFamily, surface, &supported);
    if (!supported) { std::fprintf(stderr, "[WINDOW] the Vulkan device cannot show this window\n"); failed = true; return false; }
    if (pipeline) return true;
    VkDevice d = vk->device;

    // The format the swapchain will have decides the pipeline's.
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical, surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical, surface, &n, formats.data());
    format = formats.empty() ? VK_FORMAT_B8G8R8A8_UNORM : formats[0].format;
    for (const auto& f : formats)
        if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) &&
            f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { format = f.format; break; }

    std::string error;
    const auto vs = host::vk::CompileGlsl(VK_SHADER_STAGE_VERTEX_BIT, kVertex, "window.vert", &error);
    const auto fs = host::vk::CompileGlsl(VK_SHADER_STAGE_FRAGMENT_BIT, kFragment, "window.frag", &error);
    if (vs.empty() || fs.empty()) { std::fprintf(stderr, "[WINDOW] shader: %s\n", error.c_str()); failed = true; return false; }
    VkShaderModule vm = host::vk::MakeShader(d, vs), fm = host::vk::MakeShader(d, fs);
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fm, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend{};
    blend.blendEnable = VK_TRUE;   // premultiplied
    blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.colorBlendOp = blend.alphaBlendOp = VK_BLEND_OP_ADD;
    blend.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &format;
    VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpi.pNext = &ri;
    gpi.stageCount = 2;
    gpi.pStages = stages;
    gpi.pVertexInputState = &vi;
    gpi.pInputAssemblyState = &ia;
    gpi.pViewportState = &vp;
    gpi.pRasterizationState = &rs;
    gpi.pMultisampleState = &ms;
    gpi.pColorBlendState = &cb;
    gpi.pDynamicState = &ds;
    gpi.layout = pipeLayout;
    const VkResult r = vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipeline);
    vkDestroyShaderModule(d, vm, nullptr);
    vkDestroyShaderModule(d, fm, nullptr);
    if (r != VK_SUCCESS) { pipeline = VK_NULL_HANDLE; failed = true; }
    return r == VK_SUCCESS;
}

bool Window::Impl::MakeSwapchain() {
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->physical, surface, &caps);
    const double dpr = view->devicePixelRatio();
    const uint32_t pw = uint32_t(std::lround(view->width() * dpr)), ph = uint32_t(std::lround(view->height() * dpr));
    extent = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : VkExtent2D{pw, ph};
    extent.width = std::clamp(extent.width, caps.minImageExtent.width, caps.maxImageExtent.width);
    extent.height = std::clamp(extent.height, caps.minImageExtent.height, caps.maxImageExtent.height);
    if (extent.width == 0 || extent.height == 0) return false;   // minimised

    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(vk->physical, surface, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(vk->physical, surface, &n, modes.data());
    // Mailbox where there is one: the newest frame without waiting for the display.
    const VkPresentModeKHR mode = std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR) != modes.end()
        ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;

    VkSwapchainKHR old = swapchain;
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface;
    ci.minImageCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount) ci.minImageCount = std::min(ci.minImageCount, caps.maxImageCount);
    ci.imageFormat = format;
    ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    // Copies out of it for Grab where the surface allows them.
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    grabbable = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;
    {
        std::lock_guard lock(vk->queueLock);
        vkDeviceWaitIdle(vk->device);
    }
    VkResult r = vkCreateSwapchainKHR(vk->device, &ci, nullptr, &swapchain);
    for (VkImageView v : views) vkDestroyImageView(vk->device, v, nullptr);
    for (VkSemaphore s : rendered) vkDestroySemaphore(vk->device, s, nullptr);
    views.clear();
    rendered.clear();
    if (old) vkDestroySwapchainKHR(vk->device, old, nullptr);
    if (r != VK_SUCCESS) { swapchain = VK_NULL_HANDLE; return false; }
    vkGetSwapchainImagesKHR(vk->device, swapchain, &n, nullptr);
    images.resize(n);
    vkGetSwapchainImagesKHR(vk->device, swapchain, &n, images.data());
    for (VkImage image : images) {
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView v;
        vkCreateImageView(vk->device, &vci, nullptr, &v);
        views.push_back(v);
        VkSemaphoreCreateInfo sei{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore s;
        vkCreateSemaphore(vk->device, &sei, nullptr, &s);
        rendered.push_back(s);
    }
    rebuild = false;
    return true;
}

void Window::Impl::DropSwapchain() {
    if (!vk) return;
    {
        std::lock_guard lock(vk->queueLock);
        vkDeviceWaitIdle(vk->device);
    }
    for (VkImageView v : views) vkDestroyImageView(vk->device, v, nullptr);
    for (VkSemaphore s : rendered) vkDestroySemaphore(vk->device, s, nullptr);
    views.clear();
    rendered.clear();
    if (swapchain) vkDestroySwapchainKHR(vk->device, swapchain, nullptr);
    swapchain = VK_NULL_HANDLE;
}

void Window::Impl::Measure() {
    if (!view) return;
    layout = Fit(mode, view->width(), view->height(), fullScreen ? 1 : 0);
    visible.store(view->isExposed() && view->width() > 0 && view->height() > 0);
}

void Window::Impl::Draw() {
    if (!visible.load() || !InitSurface()) return;
    if ((rebuild || !swapchain) && !MakeSwapchain()) return;
    VkDevice d = vk->device;
    Frame& f = frames[frame];
    vkWaitForFences(d, 1, &f.done, VK_TRUE, UINT64_MAX);
    uint32_t index = 0;
    VkResult r = vkAcquireNextImageKHR(d, swapchain, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!MakeSwapchain()) return;
        r = vkAcquireNextImageKHR(d, swapchain, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &index);
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        std::fprintf(stderr, "[WINDOW] vkAcquireNextImageKHR failed: %d\n", int(r));
        if (r == VK_ERROR_SURFACE_LOST_KHR) { DropSwapchain(); surface = VK_NULL_HANDLE; }
        rebuild = true;
        return;
    }
    if (r == VK_SUBOPTIMAL_KHR) rebuild = true;
    vkResetFences(d, 1, &f.done);
    fresh.store(false);

    // The pictures this frame's textures do not have yet go through its staging buffer.
    struct Shown {
        uint32_t width = 1, height = 1;
        bool off = true;
        const host::vk::ScanImage* scan = nullptr;
        const host::vk::ScanImage* ovl = nullptr;
        uint32_t ovlWidth = 0, ovlHeight = 0, alphaControl = 2;
        float grph = 1, ovlScale = 0;
        bool ovlEnabled = false;
    } shown[2];
    bool upload[2] = {};
    {
        std::lock_guard lock(presentLock);
        for (int s = 0; s < 2; s++) {
            const Picture& p = pictures[s];
            shown[s].width = p.width;
            shown[s].height = p.height;
            shown[s].off = p.off;
            shown[s].scan = p.scan;
            shown[s].ovl = p.ovl;
            shown[s].ovlWidth = p.ovlWidth; shown[s].ovlHeight = p.ovlHeight;
            shown[s].alphaControl = p.alphaControl;
            shown[s].grph = p.grph; shown[s].ovlScale = p.ovlScale;
            shown[s].ovlEnabled = p.ovlEnabled;
            if (!p.off && !p.scan && f.screens[s].serial != p.serial) {
                upload[s] = true;
                f.screens[s].serial = p.serial;
                for (uint32_t y = 0; y < p.height; y++)
                    std::memcpy(f.mapped + size_t(s) * kTexW * kTexH * 4 + size_t(y) * kTexW * 4,
                                p.pixels.data() + size_t(y) * p.width * 4, size_t(p.width) * 4);
            }
        }
    }

    // The on-screen display's picture, when this frame's texture has another.
    const bool osdShown = !osdImage.isNull();
    const uint32_t osdW = osdShown ? uint32_t(osdImage.width()) : 0, osdH = osdShown ? uint32_t(osdImage.height()) : 0;
    const bool osdUpload = osdShown && f.osd.serial != osdSerial;
    if (osdUpload) {
        f.osd.serial = osdSerial;
        for (uint32_t y = 0; y < osdH; y++)
            std::memcpy(f.mapped + kOsdAt + size_t(y) * kOsdW * 4, osdImage.constScanLine(int(y)), size_t(osdW) * 4);
    }

    VkCommandBuffer cmd = f.cmd;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    // The renderer's pictures were written by its own submissions, made before this one on the same queue.
    {
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        mb.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
    }
    // Each screen's descriptors: its picture (the renderer's or this frame's texture) and the overlay plane's.
    for (int s = 0; s < 2; s++) {
        Texture& t = f.screens[s];
        const VkDescriptorImageInfo ii[2] = {
            {sampler, shown[s].scan ? shown[s].scan->view : t.view,
             shown[s].scan ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {sampler, shown[s].ovl ? shown[s].ovl->view : t.view,
             shown[s].ovl ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        };
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = t.set;
        w.descriptorCount = 2;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = ii;
        vkUpdateDescriptorSets(d, 1, &w, 0, nullptr);
    }
    {
        const VkDescriptorImageInfo ii[2] = {{sampler, f.osd.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                             {sampler, f.osd.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = f.osd.set;
        w.descriptorCount = 2;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = ii;
        vkUpdateDescriptorSets(d, 1, &w, 0, nullptr);
    }
    auto barrier = [&](VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                       VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = srcStage; b.srcAccessMask = srcAccess;
        b.dstStageMask = dstStage; b.dstAccessMask = dstAccess;
        b.oldLayout = from; b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &di);
    };
    for (int s = 0; s < 2; s++) {
        if (!upload[s]) continue;
        Texture& t = f.screens[s];
        barrier(t.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy copy{};
        copy.bufferOffset = VkDeviceSize(s) * kTexW * kTexH * 4;
        copy.bufferRowLength = kTexW;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {shown[s].width, shown[s].height, 1};
        vkCmdCopyBufferToImage(cmd, f.staging, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier(t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    if (osdUpload) {
        barrier(f.osd.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy copy{};
        copy.bufferOffset = kOsdAt;
        copy.bufferRowLength = kOsdW;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {osdW, osdH, 1};
        vkCmdCopyBufferToImage(cmd, f.staging, f.osd.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier(f.osd.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }

    barrier(images[index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = views[index];
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    const float k = fullScreen ? 0.0f : 1.0f;
    ca.clearValue.color = {{kStage[0] * k, kStage[1] * k, kStage[2] * k, 1.0f}};
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, extent};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    VkViewport viewport{0, 0, float(extent.width), float(extent.height), 0, 1};
    VkRect2D scissor{{0, 0}, extent};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    const int ww = std::max(1, view->width()), wh = std::max(1, view->height());
    const double sx = double(extent.width) / std::max(1, ww), sy = double(extent.height) / std::max(1, wh);
    const Rect at[2] = {layout.tv, layout.pad};
    for (int s = 0; s < 2; s++) {
        const Rect& rect = at[s];
        if (rect.w <= 0) continue;
        Push p{};
        p.rect[0] = float(rect.x * sx / extent.width * 2 - 1);
        p.rect[1] = float(rect.y * sy / extent.height * 2 - 1);
        p.rect[2] = float(rect.w * sx / extent.width * 2);
        p.rect[3] = float(rect.h * sy / extent.height * 2);
        p.visible[0] = float(std::max(1u, shown[s].width));
        p.visible[1] = float(std::max(1u, shown[s].height));
        p.texSize[0] = float(shown[s].scan ? shown[s].scan->width : kTexW);
        p.texSize[1] = float(shown[s].scan ? shown[s].scan->height : kTexH);
        p.size[0] = float(rect.w * sx);
        p.size[1] = float(rect.h * sy);
        p.radius = float(fullScreen ? 0 : kRadius * sx);
        p.opacity = 1;
        p.flags = shown[s].off ? 1u : (shown[s].ovlEnabled ? 2u : 0u) | (shown[s].ovl ? 4u : 0u);
        p.alphaControl = shown[s].alphaControl;
        p.ovlVisible[0] = float(std::max(1u, shown[s].ovlWidth));
        p.ovlVisible[1] = float(std::max(1u, shown[s].ovlHeight));
        p.ovlTexSize[0] = float(shown[s].ovl ? shown[s].ovl->width : 1u);
        p.ovlTexSize[1] = float(shown[s].ovl ? shown[s].ovl->height : 1u);
        p.grph = shown[s].grph;
        p.ovl = shown[s].ovlScale;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 0, 1, &f.screens[s].set, 0, nullptr);
        vkCmdPushConstants(cmd, pipeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push), &p);
        vkCmdDraw(cmd, 4, 1, 0, 0);
    }
    // The on-screen display, pixel for pixel, in the top left corner of the first screen shown.
    if (osdShown) {
        const Rect& on = layout.tv.w > 0 ? layout.tv : layout.pad;
        const double inset = (fullScreen ? 14 : 10) * sx;
        const double x = std::floor(on.x * sx + inset), y = std::floor(on.y * sy + inset);
        Push p{};
        p.rect[0] = float(x / extent.width * 2 - 1);
        p.rect[1] = float(y / extent.height * 2 - 1);
        p.rect[2] = float(double(osdW) / extent.width * 2);
        p.rect[3] = float(double(osdH) / extent.height * 2);
        p.visible[0] = float(osdW); p.visible[1] = float(osdH);
        p.texSize[0] = float(kOsdW); p.texSize[1] = float(kOsdH);
        p.size[0] = float(osdW); p.size[1] = float(osdH);
        p.opacity = osdOpacity;
        p.flags = 8u;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 0, 1, &f.osd.set, 0, nullptr);
        vkCmdPushConstants(cmd, pipeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push), &p);
        vkCmdDraw(cmd, 4, 1, 0, 0);
    }
    vkCmdEndRendering(cmd);
    // Grab: the finished picture is copied to a buffer the host can read, then shown as usual.
    VkBuffer grabBuffer = VK_NULL_HANDLE;
    VkDeviceMemory grabMemory = VK_NULL_HANDLE;
    const bool grabbing = grab && grabbable &&
        vk->MakeBuffer(VkDeviceSize(extent.width) * extent.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, grabBuffer, grabMemory);
    if (grabbing) {
        barrier(images[index], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {extent.width, extent.height, 1};
        vkCmdCopyImageToBuffer(cmd, images[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, grabBuffer, 1, &copy);
        barrier(images[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
    } else {
        barrier(images[index], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
    }
    vkEndCommandBuffer(cmd);

    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = f.acquired;
    wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = rendered[index];
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = 1;
    si.pWaitSemaphoreInfos = &wait;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    si.signalSemaphoreInfoCount = 1;
    si.pSignalSemaphoreInfos = &signal;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain;
    pi.pImageIndices = &index;
    {
        std::lock_guard lock(vk->queueLock);
        vkQueueSubmit2(vk->queue, 1, &si, f.done);
        r = vkQueuePresentKHR(vk->queue, &pi);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) rebuild = true;
    else if (r != VK_SUCCESS) {
        std::fprintf(stderr, "[WINDOW] vkQueuePresentKHR failed: %d\n", int(r));
        if (r == VK_ERROR_SURFACE_LOST_KHR) { DropSwapchain(); surface = VK_NULL_HANDLE; }
        rebuild = true;
    }
    if (grabbing) {
        vkWaitForFences(d, 1, &f.done, VK_TRUE, UINT64_MAX);
        void* bytes = nullptr;
        vkMapMemory(d, grabMemory, 0, VK_WHOLE_SIZE, 0, &bytes);
        // BGRA in memory is Qt's ARGB32 on a little-endian host.
        const QImage::Format qf = format == VK_FORMAT_R8G8B8A8_UNORM ? QImage::Format_RGBA8888 : QImage::Format_ARGB32;
        QImage image(static_cast<const uchar*>(bytes), int(extent.width), int(extent.height), int(extent.width) * 4, qf);
        if (grabbed) *grabbed = image.convertToFormat(QImage::Format_RGB32);
        vkUnmapMemory(d, grabMemory);
        vkDestroyBuffer(d, grabBuffer, nullptr);
        vkFreeMemory(d, grabMemory, nullptr);
    } else if (grabBuffer) {
        vkDestroyBuffer(d, grabBuffer, nullptr);
        vkFreeMemory(d, grabMemory, nullptr);
    }
    frame = (frame + 1) % kFrames;
}

// The on-screen display's text for now, and its picture when the text changed. Like Cemu's overlay: an optional
// line of figures, and notices of the work that makes a first run stutter (shaders compiled, pipelines built).
void Window::Impl::UpdateOsd() {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    constexpr auto kHold = milliseconds(2500);      // a compile notice stays this long after the last compile
    constexpr double kFade = 0.4;                   // seconds

    for (auto& n : host::osd::TakeNotes()) osdNotes.push_back({QString::fromStdString(n.text), now + milliseconds(n.milliseconds)});
    std::erase_if(osdNotes, [&](const OsdNote& n) { return n.until <= now; });
    const uint32_t shaders = host::osd::shadersCompiled.load(std::memory_order_relaxed);
    const uint32_t pipelines = host::osd::pipelinesBuilt.load(std::memory_order_relaxed);
    if (shaders != osdShaders) {
        if (osdShaderUntil <= now) osdShaderRun = 0;
        osdShaderRun += shaders - osdShaders;
        osdShaders = shaders;
        osdShaderUntil = now + kHold;
    }
    if (pipelines != osdPipelines) {
        if (osdPipelineUntil <= now) osdPipelineRun = 0;
        osdPipelineRun += pipelines - osdPipelines;
        osdPipelines = pipelines;
        osdPipelineUntil = now + kHold;
    }

    QStringList lines;
    auto last = steady_clock::time_point::min();     // when the last notice goes
    if (osdStats && host::osd::perfSerial.load(std::memory_order_relaxed)) {
        const uint32_t fps = host::osd::fpsTenths.load(std::memory_order_relaxed);
        lines << QString("%1 FPS   %2%").arg((fps + 5) / 10).arg(host::osd::speedPercent.load(std::memory_order_relaxed));
        last = steady_clock::time_point::max();
    }
    if (osdNotices) {
        if (osdShaderUntil > now) {
            lines << (osdShaderRun == 1 ? QString("Compiled 1 shader") : QString("Compiled %1 shaders").arg(osdShaderRun));
            last = std::max(last, osdShaderUntil);
        }
        if (osdPipelineUntil > now) {
            lines << (osdPipelineRun == 1 ? QString("Built 1 pipeline") : QString("Built %1 pipelines").arg(osdPipelineRun));
            last = std::max(last, osdPipelineUntil);
        }
        for (const OsdNote& n : osdNotes) { lines << n.text; last = std::max(last, n.until); }
    }
    // The whole display fades out as its last notice goes.
    float opacity = 1;
    if (!lines.isEmpty() && last != steady_clock::time_point::max())
        opacity = float(std::clamp(duration<double>(last - now).count() / kFade, 0.0, 1.0));
    const QString text = lines.join('\n');
    if (text == osdText && opacity == osdOpacity) return;
    osdOpacity = opacity;
    fresh.store(true);
    if (text == osdText) return;
    osdText = text;
    osdSerial++;
    if (lines.isEmpty()) { osdImage = QImage(); return; }

    // Painted at the screen's scale, so the text is as sharp as the rest of the window.
    const double scale = view ? std::clamp(view->devicePixelRatio(), 1.0, 2.0) : 1.0;
    QFont font = QGuiApplication::font();
    font.setPixelSize(13);
    font.setWeight(QFont::DemiBold);
    font.setStyleStrategy(QFont::PreferAntialias);
    const QFontMetricsF fm(font);
    const double padX = 10, padY = 6, lineH = std::ceil(fm.height()) + 2;
    double textW = 0;
    for (const QString& l : lines) textW = std::max(textW, fm.horizontalAdvance(l));
    const double maxW = kOsdW / scale, maxH = kOsdH / scale;
    const int count = std::min(int(lines.size()), std::max(1, int((maxH - 2 * padY) / lineH)));
    const double w = std::min(maxW, std::ceil(textW) + 2 * padX), h = count * lineH + 2 * padY;
    QImage image(int(std::ceil(w * scale)), int(std::ceil(h * scale)), QImage::Format_RGBA8888_Premultiplied);
    image.fill(Qt::transparent);
    {
        QPainter p(&image);
        p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);
        p.scale(scale, scale);
        QPainterPath box;
        box.addRoundedRect(QRectF(0, 0, w, h), 8, 8);
        p.fillPath(box, QColor(0, 0, 0, 165));
        p.setFont(font);
        p.setPen(QColor(255, 255, 255, 240));
        for (int i = 0; i < count; i++)
            p.drawText(QRectF(padX, padY + i * lineH, w - 2 * padX, lineH), Qt::AlignLeft | Qt::AlignVCenter,
                       fm.elidedText(lines[i], Qt::ElideRight, w - 2 * padX));
    }
    osdImage = std::move(image);
}

void Window::Impl::Destroy() {
    if (!vk) return;
    VkDevice d = vk->device;
    {
        std::lock_guard lock(vk->queueLock);
        vkDeviceWaitIdle(d);
    }
    DropSwapchain();
    for (Frame& f : frames) {
        for (Texture* tp : {&f.screens[0], &f.screens[1], &f.osd}) {
            Texture& t = *tp;
            if (t.view) vkDestroyImageView(d, t.view, nullptr);
            if (t.image) vkDestroyImage(d, t.image, nullptr);
            if (t.memory) vkFreeMemory(d, t.memory, nullptr);
            t = {};
        }
        if (f.staging) vkDestroyBuffer(d, f.staging, nullptr);
        if (f.stagingMemory) vkFreeMemory(d, f.stagingMemory, nullptr);
        if (f.done) vkDestroyFence(d, f.done, nullptr);
        if (f.acquired) vkDestroySemaphore(d, f.acquired, nullptr);
        f = {};
    }
    if (pipeline) vkDestroyPipeline(d, pipeline, nullptr);
    if (pipeLayout) vkDestroyPipelineLayout(d, pipeLayout, nullptr);
    if (descriptors) vkDestroyDescriptorPool(d, descriptors, nullptr);
    if (setLayout) vkDestroyDescriptorSetLayout(d, setLayout, nullptr);
    if (sampler) vkDestroySampler(d, sampler, nullptr);
    if (pool) vkDestroyCommandPool(d, pool, nullptr);
#if !QT_CONFIG(vulkan)
    if (surface) vkDestroySurfaceKHR(vk->instance, surface, nullptr);   // Qt's QVulkanInstance owns its surfaces
#endif
    pipeline = VK_NULL_HANDLE; pipeLayout = VK_NULL_HANDLE; descriptors = VK_NULL_HANDLE; setLayout = VK_NULL_HANDLE;
    sampler = VK_NULL_HANDLE; pool = VK_NULL_HANDLE; surface = VK_NULL_HANDLE;
    vk = nullptr;
}

Window::Window() : impl_(new Impl()) { impl_->owner = this; }
Window::~Window() { Shutdown(); delete impl_; }

bool Window::Init(ViewMode mode) {
    auto& a = *impl_;
    a.mode = mode;
    if (!a.InitDevice()) return false;
#if QT_CONFIG(vulkan)
    a.qvk.setVkInstance(a.vk->instance);
    if (!a.qvk.create()) { std::fprintf(stderr, "[WINDOW] Qt cannot use the Vulkan instance\n"); return false; }
#endif
    a.view = new ScreenView(impl_);
    a.viewAlive = a.view;
    a.view->setMinimumSize(QSize(320, 180));
    return true;
}

void Window::Shutdown() {
    auto& a = *impl_;
    if (!a.view) return;
    a.Destroy();
    // The main window's container owns the view once it is embedded and deletes it with itself.
    if (a.viewAlive && !a.view->parent()) delete a.view;
    a.view = nullptr;
}

QWindow* Window::View() const { return impl_->view; }

void Window::SetInputConfig(const InputConfig& cfg) { controls_.SetConfig(cfg); }

void Window::SetCaptureActive(bool active) {
    impl_->capturing = active;
    // The input window waiting for a key or a button: neither reaches the console meanwhile.
    controls_.SetHostPadsEnabled(!active);
    if (active) { console::TheUsbKeyboard().ReleaseAll(); ReleaseKeys(); }
}

void Window::SetUsbKeyboard(bool enabled) {
    if (usbKeyboard_ == enabled) return;
    usbKeyboard_ = enabled;
    if (!enabled) console::TheUsbKeyboard().ReleaseAll();
}

std::vector<std::string> Window::TakeDroppedFiles() {
    std::vector<std::string> files;
    files.swap(impl_->dropped);
    return files;
}

bool Window::Visible() const { return impl_->visible.load(std::memory_order_relaxed); }

ViewMode Window::GetViewMode() const { return impl_->mode; }

bool Window::FullScreen() const { return impl_->fullScreen; }
void Window::SetFullScreen(bool on) { if (impl_->fullScreenHook && on != impl_->fullScreen) impl_->fullScreenHook(on); }
void Window::SetFullScreenHook(std::function<void(bool)> hook) { impl_->fullScreenHook = std::move(hook); }
void Window::FullScreenChanged(bool on) {
    impl_->fullScreen = on;
    impl_->Measure();
    impl_->fresh.store(true);
}

void Window::SetOsd(bool statistics, bool notices) {
    impl_->osdStats = statistics;
    impl_->osdNotices = notices;
}

void Window::SetViewMode(ViewMode mode) {
    if (mode == impl_->mode) return;
    impl_->mode = mode;
    impl_->Measure();
    impl_->fresh.store(true);
}

double Window::FitHeight(ViewMode mode, double width) {
    double sw, sh;
    StageSize(mode, sw, sh);
    return 2 * kMargin + Gap(mode) + (width - 2 * kMargin) * sh / sw;
}

void Window::FirstSize(ViewMode mode, double w, double h, int& width, int& height) {
    double sw, sh;
    StageSize(mode, sw, sh);
    const double k = 0.85 * std::min({1.0, w / sw, (h - 60) / sh});
    width = int(sw * k + 2 * kMargin);
    height = int(std::lround(FitHeight(mode, width)));
}

void Window::SetFocused(bool focused) {
    if (focused == focused_) return;
    focused_ = focused;
    if (!focused) {
        ReleaseKeys();
        if (usbKeyboard_) console::TheUsbKeyboard().ReleaseAll();
    }
}

void Window::ReleaseKeys() { std::fill(std::begin(held_), std::end(held_), false); }

void Window::Key(int sc, bool down, bool ctrl, bool alt) {
    auto& a = *impl_;
    if (sc <= 0 || sc >= int(std::size(held_))) return;
    const bool usb = usbKeyboard_ && !ctrl && !a.capturing;
    auto usbKey = [&](bool pressed) {
        if (sc >= 0x04 && sc <= 0xE7 && sc != SDL_SCANCODE_LGUI && sc != SDL_SCANCODE_RGUI)
            console::TheUsbKeyboard().SetKey(uint8_t(sc), pressed);
    };
    if (!down) {
        held_[sc] = false;
        if (usbKeyboard_) usbKey(false);
        return;
    }
    if (a.capturing) return;
    if (sc == SDL_SCANCODE_F12 && !ctrl) { consoleSync_ = true; return; }
    if (sc == SDL_SCANCODE_F11 || (alt && (sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER))) { SetFullScreen(!a.fullScreen); return; }
    // Escape leaves full screen, as in the system's players (unless it is the console's keyboard's key).
    if (sc == SDL_SCANCODE_ESCAPE && !usb && a.fullScreen) { SetFullScreen(false); return; }
    held_[sc] = true;
    if (usb) usbKey(true);
}

void Window::Tick() {
    auto& a = *impl_;
    if (!a.view) return;
    a.UpdateOsd();
    if (a.fresh.load() && a.visible.load()) a.Draw();

    // Ctrl is the program's own modifier (its shortcuts), as Command was on the Mac: no controller sees it.
    const bool command = held_[SDL_SCANCODE_LCTRL] || held_[SDL_SCANCODE_RCTRL];
    const bool* ks = focused_ && !command && !a.capturing && !usbKeyboard_ ? held_ : nullptr;

    // The pointer: GamePad touch here, the Wii Remote's pointer in Controls (view coordinates, from the top left).
    const Rect pad = a.layout.pad, tv = a.layout.tv;
    const bool over = a.inside && focused_;
    PointerState ptr;
    ptr.overTv = over && Inside(tv, a.mx, a.my);
    ptr.overPad = !ptr.overTv && over && Inside(pad, a.mx, a.my);
    const Rect at = ptr.overPad ? pad : tv;
    if (ptr.overTv || ptr.overPad) { ptr.x = int((a.mx - at.x) * 1000 / at.w); ptr.y = int((a.my - at.y) * 1000 / at.h); }
    ptr.left = a.left && focused_;
    ptr.right = a.right && focused_;
    controls_.Update(ks, ptr);

    gamepad::Input in = controls_.GamePad();
    if (focused_ && a.left && pad.w > 0) {
        const double x = (a.mx - pad.x) * kPadW / pad.w, y = (a.my - pad.y) * kPadH / pad.h;
        if (x >= 0 && x < kPadW && y >= 0 && y < kPadH) { in.touch = true; in.tx = int(x); in.ty = int(y); }
    }
    input_ = in;
}

QImage Window::Grab() {
    auto& a = *impl_;
    QImage image;
    if (!a.view || !a.visible.load()) return image;
    a.grab = true;
    a.grabbed = &image;
    a.Draw();
    a.grab = false;
    a.grabbed = nullptr;
    return image;
}

void Window::Present(Screen tv, Screen pad) {
    if (!impl_->view) return;
    std::lock_guard lock(impl_->presentLock);
    auto take = [&](const Screen& s, Impl::Picture& p) {
        if (s.poweredOff) {
            if (!p.off) { p.off = true; p.serial++; }
            return;
        }
        if (s.texture) { // the renderer's picture (Renderer::ScanoutTexture), drawn from where it is
            const auto* scan = static_cast<const host::vk::ScanImage*>(s.texture);
            p.scan = scan;
            p.width = std::max(1u, std::min(s.width, scan->width));
            p.height = std::max(1u, std::min(s.height, scan->height));
            p.ovl = static_cast<const host::vk::ScanImage*>(s.ovlTexture);
            p.ovlWidth = p.ovl ? std::max(1u, std::min(s.ovlWidth, p.ovl->width)) : 1u;
            p.ovlHeight = p.ovl ? std::max(1u, std::min(s.ovlHeight, p.ovl->height)) : 1u;
            p.alphaControl = s.alphaControl;
            p.grph = s.grphScale;
            p.ovlScale = s.ovlScale;
            p.ovlEnabled = s.ovlEnabled;
            p.off = false;
            p.serial++;
            return;
        }
        if (!s.pixels) return;
        const uint32_t w = std::min<uint32_t>(s.width, kTexW), h = std::min<uint32_t>(s.height, kTexH);
        if (!w || !h) return;
        p.scan = p.ovl = nullptr;
        p.ovlEnabled = false; // composited on the CPU
        p.width = w;
        p.height = h;
        for (uint32_t y = 0; y < h; y++)
            std::memcpy(p.pixels.data() + size_t(y) * w * 4, s.pixels + size_t(y) * s.width * 4, size_t(w) * 4);
        p.off = false;
        p.serial++;
    };
    take(tv, impl_->pictures[0]);
    take(pad, impl_->pictures[1]);
    impl_->fresh.store(true);
}

} // namespace app
