#include "host/gpu/vk_context.h"
#include "host/osd.h"
#include "debug/switches.h"
#include <shaderc/shaderc.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>

namespace host::vk {

namespace {

bool Has(const std::vector<VkExtensionProperties>& list, const char* name) {
    return std::any_of(list.begin(), list.end(), [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; });
}

Context* Make() {
    auto* c = new Context;
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> available(n);
    vkEnumerateInstanceExtensionProperties(nullptr, &n, available.data());
    std::vector<const char*> extensions;
    for (const char* name : {"VK_KHR_surface", "VK_KHR_xlib_surface", "VK_KHR_xcb_surface", "VK_KHR_wayland_surface",
                             "VK_KHR_win32_surface", "VK_EXT_metal_surface", "VK_EXT_swapchain_colorspace"})
        if (Has(available, name)) extensions.push_back(name);

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Virtual Wii U";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
#ifdef __APPLE__
    if (Has(available, "VK_KHR_portability_enumeration")) {
        extensions.push_back("VK_KHR_portability_enumeration");
        ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#endif
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = uint32_t(extensions.size());
    ici.ppEnabledExtensionNames = extensions.data();
    if (vkCreateInstance(&ici, nullptr, &c->instance) != VK_SUCCESS) {
        std::fprintf(stderr, "[VULKAN] no Vulkan instance\n");
        delete c;
        return nullptr;
    }

    // The most capable device: discrete, then integrated, then any (a software one last).
    vkEnumeratePhysicalDevices(c->instance, &n, nullptr);
    std::vector<VkPhysicalDevice> devices(n);
    vkEnumeratePhysicalDevices(c->instance, &n, devices.data());
    auto rank = [](const VkPhysicalDeviceProperties& p) {
        if (p.apiVersion < VK_API_VERSION_1_3) return -1;
        switch (p.deviceType) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 4;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 2;
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return 0;
        default: return 1;
        }
    };
    int best = -1;
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        if (rank(p) > best) { best = rank(p); c->physical = d; c->properties = p; }
    }
    if (!c->physical) {
        std::fprintf(stderr, "[VULKAN] no Vulkan 1.3 device\n");
        vkDestroyInstance(c->instance, nullptr);
        delete c;
        return nullptr;
    }
    vkGetPhysicalDeviceMemoryProperties(c->physical, &c->memory);

    vkGetPhysicalDeviceQueueFamilyProperties(c->physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(c->physical, &n, families.data());
    for (uint32_t i = 0; i < n; i++)
        if ((families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            c->queueFamily = i;
            break;
        }

    vkEnumerateDeviceExtensionProperties(c->physical, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> deviceAvailable(n);
    vkEnumerateDeviceExtensionProperties(c->physical, nullptr, &n, deviceAvailable.data());
    std::vector<const char*> deviceExtensions;
    c->swapchain = Has(deviceAvailable, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (Has(deviceAvailable, "VK_KHR_portability_subset")) deviceExtensions.push_back("VK_KHR_portability_subset");
    if (c->swapchain) deviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (Has(deviceAvailable, "VK_KHR_sampler_mirror_clamp_to_edge")) deviceExtensions.push_back("VK_KHR_sampler_mirror_clamp_to_edge");
    // The guest's sample positions (PA_SC_AA_SAMPLE_LOCS), set by the renderer for every multisampled draw.
    if (Has(deviceAvailable, VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME)) {
        VkPhysicalDeviceSampleLocationsPropertiesEXT sl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &sl;
        vkGetPhysicalDeviceProperties2(c->physical, &p2);
        const VkSampleCountFlags need = VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT;
        if ((sl.sampleLocationSampleCounts & need) == need && sl.sampleLocationCoordinateRange[0] <= 0.0f &&
            sl.sampleLocationCoordinateRange[1] >= 0.9375f) {
            deviceExtensions.push_back(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);
            c->sampleLocations = true;
        }
    }

    // Optional features the renderer can use where the device has them.
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(c->physical, &have);
    VkPhysicalDeviceFeatures& want = c->features;
    want.logicOp = have.logicOp;
    want.independentBlend = have.independentBlend;
    want.dualSrcBlend = have.dualSrcBlend;
    want.depthClamp = have.depthClamp;
    want.fillModeNonSolid = have.fillModeNonSolid;
    want.samplerAnisotropy = have.samplerAnisotropy;
    want.vertexPipelineStoresAndAtomics = have.vertexPipelineStoresAndAtomics;
    want.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics;
    want.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
    want.imageCubeArray = have.imageCubeArray;
    want.sampleRateShading = have.sampleRateShading;
    want.textureCompressionBC = have.textureCompressionBC;
    want.shaderClipDistance = have.shaderClipDistance;
    want.largePoints = have.largePoints;
    want.fullDrawIndexUint32 = have.fullDrawIndexUint32;
    VkPhysicalDeviceVulkan12Features have12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 have2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    have2.pNext = &have12;
    vkGetPhysicalDeviceFeatures2(c->physical, &have2);
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    v13.dynamicRendering = VK_TRUE;
    v13.synchronization2 = VK_TRUE;
    v13.shaderDemoteToHelperInvocation = VK_TRUE; // what shaderc makes of a pixel kill (required in 1.3)
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    v12.pNext = &v13;
    v12.timelineSemaphore = VK_TRUE; // the renderer numbers its submissions with one
    v12.samplerMirrorClampToEdge = have12.samplerMirrorClampToEdge;
    c->mirrorClampToEdge = have12.samplerMirrorClampToEdge;

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = c->queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &v12;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(deviceExtensions.size());
    dci.ppEnabledExtensionNames = deviceExtensions.data();
    dci.pEnabledFeatures = &want;
    if (vkCreateDevice(c->physical, &dci, nullptr, &c->device) != VK_SUCCESS) {
        std::fprintf(stderr, "[VULKAN] the device could not be opened: %s\n", c->properties.deviceName);
        vkDestroyInstance(c->instance, nullptr);
        delete c;
        return nullptr;
    }
    vkGetDeviceQueue(c->device, c->queueFamily, 0, &c->queue);
    std::printf("[VULKAN] %s (Vulkan %u.%u, driver %u)\n", c->properties.deviceName, VK_API_VERSION_MAJOR(c->properties.apiVersion),
                VK_API_VERSION_MINOR(c->properties.apiVersion), c->properties.driverVersion);
    return c;
}

} // namespace

Context* Get() {
    static Context* context = Make();
    return context;
}

uint32_t Context::MemoryType(uint32_t bits, VkMemoryPropertyFlags flags) const {
    for (uint32_t i = 0; i < memory.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return UINT32_MAX;
}

bool Context::MakeImage(const VkImageCreateInfo& info, VkImage& image, VkDeviceMemory& mem) const {
    if (vkCreateImage(device, &info, nullptr, &image) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = MemoryType(req.memoryTypeBits, 0);
    if (vkAllocateMemory(device, &ai, nullptr, &mem) != VK_SUCCESS) {
        vkDestroyImage(device, image, nullptr);
        image = VK_NULL_HANDLE;
        return false;
    }
    vkBindImageMemory(device, image, mem, 0);
    return true;
}

bool Context::MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags, VkBuffer& buffer,
                         VkDeviceMemory& mem) const {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    if (vkCreateBuffer(device, &bi, nullptr, &buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemoryType(req.memoryTypeBits, flags);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &mem) != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        buffer = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(device, buffer, mem, 0);
    return true;
}

std::filesystem::path CacheDir() {
    std::filesystem::path dir;
#ifdef _WIN32
    if (const char* l = std::getenv("LOCALAPPDATA"); l && *l) dir = std::filesystem::path(l) / "Virtual Wii U";
#else
    if (const char* x = std::getenv("XDG_CACHE_HOME"); x && *x) dir = std::filesystem::path(x) / "Virtual Wii U";
    else if (const char* h = std::getenv("HOME"); h && *h) dir = std::filesystem::path(h) / ".cache" / "Virtual Wii U";
#endif
    if (!dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
    }
    return dir;
}

namespace {

// Compiled shaders kept on disk (shaders_v1.bin in the cache folder), so that a program the guest uses is
// translated once per machine, not once per run: records of [key 16 bytes][word count 4][SPIR-V], appended as
// they are made. The key is two 64-bit hashes of the stage and the GLSL. A record cut short (the program ended
// while writing) ends the reading. Off with gpu.shader.salt (shader experiments), like the pipeline cache.
struct SpirvCache {
    struct Key {
        uint64_t a, b;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash { size_t operator()(const Key& k) const { return size_t(k.a ^ (k.b * 0x9E3779B97F4A7C15ull)); } };
    std::mutex mu;
    std::unordered_map<Key, std::vector<uint32_t>, KeyHash> map;
    FILE* out = nullptr;
    bool on = false;

    SpirvCache() {
        if (debug::Value("gpu.shader.salt") != nullptr) return;
        const auto dir = CacheDir();
        if (dir.empty()) return;
        const auto path = (dir / "shaders_v1.bin").string();
        if (FILE* f = std::fopen(path.c_str(), "rb")) {
            for (;;) {
                Key k;
                uint32_t n = 0;
                if (std::fread(&k, sizeof k, 1, f) != 1 || std::fread(&n, 4, 1, f) != 1 || n == 0 || n > (64u << 20)) break;
                std::vector<uint32_t> words(n);
                if (std::fread(words.data(), 4, n, f) != n) break;
                map[k] = std::move(words);
            }
            std::fclose(f);
        }
        out = std::fopen(path.c_str(), "ab");
        on = true;
    }
    ~SpirvCache() { if (out) std::fclose(out); }

    static Key Make(VkShaderStageFlagBits stage, const std::string& source) {
        // FNV-1a and a multiply-xorshift hash, each seeded with the stage and the compiler settings' version.
        uint64_t a = 0xCBF29CE484222325ull ^ uint64_t(stage) ^ 0x100u, b = 0x6A09E667F3BCC909ull + uint64_t(stage);
        for (unsigned char c : source) {
            a = (a ^ c) * 0x100000001B3ull;
            b = (b + c) * 0xFF51AFD7ED558CCDull;
            b ^= b >> 29;
        }
        return {a, b ^ source.size()};
    }
    bool Find(const Key& k, std::vector<uint32_t>& words) {
        std::lock_guard l(mu);
        auto it = map.find(k);
        if (it == map.end()) return false;
        words = it->second;
        return true;
    }
    void Put(const Key& k, const std::vector<uint32_t>& words) {
        std::lock_guard l(mu);
        if (!map.emplace(k, words).second || !out) return;
        const uint32_t n = uint32_t(words.size());
        std::fwrite(&k, sizeof k, 1, out);
        std::fwrite(&n, 4, 1, out);
        std::fwrite(words.data(), 4, n, out);
        std::fflush(out);
    }
};

SpirvCache& Cache() {
    static SpirvCache c;
    return c;
}

} // namespace

std::vector<uint32_t> CompileGlsl(VkShaderStageFlagBits stage, const std::string& source, const char* name, std::string* error) {
    auto& cache = Cache();
    const auto key = SpirvCache::Make(stage, source);
    std::vector<uint32_t> out;
    if (cache.on && cache.Find(key, out)) return out;
    static shaderc_compiler_t compiler = shaderc_compiler_initialize();
    shaderc_shader_kind kind = shaderc_glsl_vertex_shader;
    switch (stage) {
    case VK_SHADER_STAGE_FRAGMENT_BIT: kind = shaderc_glsl_fragment_shader; break;
    case VK_SHADER_STAGE_COMPUTE_BIT: kind = shaderc_glsl_compute_shader; break;
    case VK_SHADER_STAGE_GEOMETRY_BIT: kind = shaderc_glsl_geometry_shader; break;
    default: break;
    }
    shaderc_compile_options_t options = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    // No SPIR-V optimisation: the driver's own compiler optimises the program, and the SPIR-V optimiser was most of
    // the time a new program took to build (the game waits for it, where a real Wii U has nothing to build).
    shaderc_compile_options_set_optimization_level(options, shaderc_optimization_level_zero);
    shaderc_compilation_result_t r = shaderc_compile_into_spv(compiler, source.data(), source.size(), kind, name, "main", options);
    shaderc_compile_options_release(options);
    if (shaderc_result_get_compilation_status(r) == shaderc_compilation_status_success) {
        const size_t bytes = shaderc_result_get_length(r);
        out.resize(bytes / 4);
        std::memcpy(out.data(), shaderc_result_get_bytes(r), bytes);
        if (cache.on) cache.Put(key, out);
        osd::shadersCompiled.fetch_add(1, std::memory_order_relaxed);
    } else if (error) {
        *error = shaderc_result_get_error_message(r);
    }
    shaderc_result_release(r);
    return out;
}

VkShaderModule MakeShader(VkDevice device, const std::vector<uint32_t>& spirv) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = spirv.size() * 4;
    ci.pCode = spirv.data();
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(device, &ci, nullptr, &m);
    return m;
}

} // namespace host::vk
