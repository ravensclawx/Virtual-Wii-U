#include "console/memory.h"
#include "host/gpu/shader.h"
#include <array>
#include <cstdio>

int main() {
    console::Bus bus;
    host::R700ShaderCompiler compiler;
    constexpr uint32_t pc = 0x10100000;
    auto put = [&](uint32_t offset, uint32_t word) {
        bus.Write32(pc + offset, __builtin_bswap32(word));
    };
    std::array<uint16_t, 16> depth{};
    auto shader = [&]() {
        return compiler.GetPixelShader(bus, pc, nullptr, 0, depth.data())->source;
    };
    put(4, 1 << 21); // NOP, end
    // Each texture unit and sampler the program uses is a binding of its own (see FinalizeResources in shader.cpp).
    if (shader().find("binding = 0)") == std::string::npos || shader().find("uniform texture") != std::string::npos) return 1;

    // Sample texture slot 11 with sampler 3. The two ranges must be
    // independent and the sampler need not share its texture's index.
    put(0, 8);
    put(4, (1 << 23) | (1 << 21));
    put(64, (11 << 8) | 0x10);
    put(68, 3u << 28);
    put(72, 3 << 15);
    auto has = [](const std::string& src, const char* arg) {
        if (src.find(arg) != std::string::npos) return true;
        std::fprintf(stderr, "Missing shader declaration %s\n", arg);
        return false;
    };
    auto s = shader();
    if (!has(s, "layout(set = 0, binding = 27) uniform texture2D T2_11;") ||
        !has(s, "layout(set = 0, binding = 67) uniform sampler S_3;") || s.find("textureCube") != std::string::npos) return 1;
    depth[11] = 0x100; // a cube map: sampled with unit 15's sampler
    s = shader();
    if (!has(s, "layout(set = 0, binding = 43) uniform textureCube TC_11;") ||
        !has(s, "layout(set = 0, binding = 79) uniform sampler S_15;")) return 1;
    depth[11] = 0x204; // a 2D array of 4 layers
    if (!has(shader(), "layout(set = 0, binding = 59) uniform texture2DArray TA_11;")) return 1;
    depth[11] = 4; // a 3D texture: an atlas of its slices, unit 15's sampler
    if (!has(shader(), "layout(set = 0, binding = 79) uniform sampler S_15;")) return 1;
    compiler.SetPsProbe(pc, -1, "vec4(1.0)");
    if (!has(shader(), "vec4(1.0)")) return 1;
    return 0;
}
