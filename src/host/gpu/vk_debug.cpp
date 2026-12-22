// The renderer's debugging aids: the debug folder, draw dumps, render-target dumps (from debug_dump.mm at macos-final).
#include "host/gpu/vk_renderer_impl.h"
#include <filesystem>

namespace host {

namespace vk_detail {

static std::string g_debugDir;
const std::string& DebugDir() {
    if (g_debugDir.empty()) {
        const char* e = debug::Value("dump.dir");
        g_debugDir = (e && *e) ? std::string(e) : (std::filesystem::temp_directory_path() / "Virtual-Wii-U").string();
    }
    return g_debugDir;
}
std::string DebugPath(const std::string& name) { return DebugDir() + "/" + name; }
void MakeDebugDir(const char* sub) { std::error_code ec; std::filesystem::create_directories(DebugPath(sub), ec); }
volatile std::sig_atomic_t g_dumpSignal = 0;
void OnDumpSignal(int) { g_dumpSignal = 1; }
uint64_t g_dumpFrom = ~0ull;
uint32_t g_dumpN = 0;
void DumpArm(uint64_t draw, uint32_t vsAddr, uint32_t cbBase) {
    static const uint32_t n = [](){ const char* e = debug::Value("gpu.dump"); return e ? uint32_t(std::atoi(e)) : 0u; }();
    static const uint64_t from = [](){ const char* e = debug::Value("gpu.dump.from"); return e ? uint64_t(std::atoll(e)) : 0ull; }();
    static const uint32_t trigVs = [](){ const char* e = debug::Value("gpu.dump.vs"); return e ? uint32_t(std::strtoul(e, nullptr, 16)) : 0u; }();
    if (!n || g_dumpFrom != ~0ull) return;
    g_dumpN = n;
    static const uint32_t trigCb = [](){ const char* e = debug::Value("gpu.dump.cb"); return e ? uint32_t(std::strtoul(e, nullptr, 16)) : 0u; }();
    if (trigCb) { if (draw >= from && cbBase == trigCb) g_dumpFrom = draw; return; }
    if (!trigVs) g_dumpFrom = from;
    else if (draw >= from && vsAddr == trigVs) g_dumpFrom = draw;
}

uint32_t g_dbgZEqual = 2u;
uint32_t g_dbgFlags = 0u, g_dbgFlagsBase = 0u;

} // namespace vk_detail

void SetDebugDir(const std::string& dir) { vk_detail::g_debugDir = dir; }

void Renderer::Impl::WritePpm(const char* path, const RenderTarget& rt, const std::vector<uint8_t>& px) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", rt.width, rt.height);
    std::vector<uint8_t> row(rt.width * 3u), row8(rt.width * 4u);
    for (uint32_t y = 0; y < rt.height; y++) {
        RtRowToRgba8(rt.fmtKind, px.data() + size_t(y) * rt.width * RtTexelBytes(rt.fmtKind), row8.data(), rt.width);
        for (uint32_t x = 0; x < rt.width; x++) {
            row[x * 3] = row8[x * 4]; row[x * 3 + 1] = row8[x * 4 + 1]; row[x * 3 + 2] = row8[x * 4 + 2];
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

void Renderer::Impl::DumpAllRenderTargets(uint64_t tag) {
    Flush(7);
    MakeDebugDir("rtdump");
    std::vector<uint8_t> px;
    for (auto& [k, rt] : rtCache) {
        if (!rt.resident) continue;
        ReadColor(rt, px);
        char path[1024];
        std::snprintf(path, sizeof path, "%s/rtdump/d%06llu_%08x_%ux%u_w%llu.ppm", DebugDir().c_str(), (unsigned long long)tag,
                      rt.cb0Base, rt.width, rt.height, (unsigned long long)rt.writeSeq);
        WritePpm(path, rt, px);
    }
}

} // namespace host
