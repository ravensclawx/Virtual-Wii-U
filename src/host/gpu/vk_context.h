// The host's Vulkan device, one for the program: the window draws the screens with it and the renderer draws the
// graphics chip's work with it, so the window can show the renderer's pictures without a readback.
#pragma once
#include <filesystem>
#include <vulkan/vulkan.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace host::vk {

struct Context {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkQueue queue = VK_NULL_HANDLE;
    std::mutex queueLock;            // held for every vkQueueSubmit and vkQueuePresentKHR
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceFeatures features{};   // the optional features that were turned on
    bool mirrorClampToEdge = false;  // samplerMirrorClampToEdge (Vulkan 1.2) is on
    bool swapchain = false;          // VK_KHR_swapchain is on (there is a window system)
    bool sampleLocations = false;    // VK_EXT_sample_locations is on, for 2, 4 and 8 samples on a 1x1 grid

    // A memory type for `bits` (from VkMemoryRequirements) with `flags`; UINT32_MAX when there is none.
    uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags flags) const;
    // An image or buffer with memory of its own, bound.
    bool MakeImage(const VkImageCreateInfo& info, VkImage& image, VkDeviceMemory& mem) const;
    bool MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags, VkBuffer& buffer,
                    VkDeviceMemory& mem) const;
};

// A picture of the graphics chip's renderer for the window (Renderer::ScanoutTexture): a copy of a scan-out target
// made in the renderer's own submissions, which come before the window's on the one queue. GENERAL layout.
struct ScanImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
};

// The context, made on first use: Vulkan 1.3, the instance with every window-system surface extension the loader
// has, the device with the most capable GPU (a discrete one first). Null when there is no Vulkan 1.3 device.
Context* Get();

// The program's cache folder, made if missing: Linux $XDG_CACHE_HOME (or ~/.cache), Windows %LOCALAPPDATA%, each
// with "Virtual Wii U". Empty when there is none.
std::filesystem::path CacheDir();

// GLSL (version 450) to SPIR-V, kept in the cache folder. Empty on error, with the compiler's message in `error`.
std::vector<uint32_t> CompileGlsl(VkShaderStageFlagBits stage, const std::string& source, const char* name,
                                  std::string* error = nullptr);
VkShaderModule MakeShader(VkDevice device, const std::vector<uint32_t>& spirv);

} // namespace host::vk
