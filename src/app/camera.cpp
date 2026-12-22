// See camera.h. SDL3's camera (V4L2 or PipeWire on Linux, Media Foundation on Windows), polled from the main
// thread, which calls HostCamera often.
#include "app/camera.h"
#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <tuple>
#include <vector>

namespace app {

namespace {

SDL_Camera* g_camera = nullptr;
SDL_CameraID g_cameraId = 0;
std::string g_cameraDevice;
Uint64 g_checkAt = 0;          // when to see again that it is still plugged in
Uint64 g_lastFrameAt = 0;      // when the last frame arrived (detects stalled/unplugged cameras on Windows)
bool g_approved = false;
Uint64 g_retryAt = 0;          // no camera could be opened: when to look again (one may be plugged in)
bool g_saidNone = false;

// The camera's own mode nearest the GamePad's picture: 640 x 480 if it has it; else the smallest 4:3 mode at least
// that big; else the smallest mode at least 480 rows high; else its largest. Among equal sizes, a format SDL turns
// into RGB without decompressing (not MJPG) and then the higher frame rate. False: let SDL choose.
bool ChooseSpec(SDL_CameraID id, SDL_CameraSpec& out) {
    int count = 0;
    SDL_CameraSpec** specs = SDL_GetCameraSupportedFormats(id, &count);
    if (!specs) return false;
    auto rank = [](const SDL_CameraSpec& s) {
        const long area = long(s.width) * s.height;
        int tier;
        if (s.width == 640 && s.height == 480) tier = 0;
        else if (s.width * 3 == s.height * 4 && s.width >= 640) tier = 1;
        else if (s.height >= 480) tier = 2;
        else tier = 3;
        const double fps = s.framerate_denominator ? double(s.framerate_numerator) / s.framerate_denominator : 0;
        // Lower is better: tier, then size (largest first for tier 3), then not MJPG, then rate.
        return std::make_tuple(tier, tier == 3 ? -area : area, s.format == SDL_PIXELFORMAT_MJPG ? 1 : 0, -fps);
    };
    const SDL_CameraSpec* best = nullptr;
    for (int i = 0; i < count; i++) if (specs[i] && (!best || rank(*specs[i]) < rank(*best))) best = specs[i];
    if (best) out = *best;
    SDL_free(specs);
    return best != nullptr;
}

// A picture from the host's camera (any size and format): cut to 4:3 from the middle and scaled to 640 x 480.
void Give(SDL_Surface* frame, void (*give)(const unsigned char*)) {
    SDL_Surface* rgba = SDL_ConvertSurface(frame, SDL_PIXELFORMAT_RGBA32);
    if (!rgba) return;
    static std::vector<unsigned char> out(640 * 480 * 4);
    const int w = rgba->w, h = rgba->h;
    if (w >= 16 && h >= 16) {
        int cw = w, ch = h;
        if (w * 3 > h * 4) cw = h * 4 / 3; else ch = w * 3 / 4;
        const int x0 = (w - cw) / 2, y0 = (h - ch) / 2;
        const auto* base = static_cast<const unsigned char*>(rgba->pixels);
        for (int y = 0; y < 480; y++) {
            const unsigned char* row = base + size_t(y0 + y * ch / 480) * size_t(rgba->pitch);
            unsigned char* q = &out[size_t(y) * 640 * 4];
            for (int x = 0; x < 640; x++, q += 4) {
                const unsigned char* p = row + size_t(x0 + x * cw / 640) * 4;
                q[0] = p[0]; q[1] = p[1]; q[2] = p[2]; q[3] = 255;
            }
        }
        give(out.data());
    }
    SDL_DestroySurface(rgba);
}

void Close(void (*give)(const unsigned char*)) {
    SDL_CloseCamera(g_camera);
    g_camera = nullptr;
    g_cameraId = 0;
    g_lastFrameAt = 0;
    g_approved = false;
    give(nullptr);
}

} // namespace

std::vector<std::string> ListCameras() {
    std::vector<std::string> out;
    if (!SDL_WasInit(SDL_INIT_CAMERA) && !SDL_InitSubSystem(SDL_INIT_CAMERA)) return out;
    int count = 0;
    SDL_CameraID* ids = SDL_GetCameras(&count);
    for (int i = 0; ids && i < count; i++) {
        if (const char* name = SDL_GetCameraName(ids[i]); name && *name) out.emplace_back(name);
    }
    SDL_free(ids);
    return out;
}

void HostCamera(bool wanted, void (*give)(const unsigned char*), const std::string& device) {
    if (!wanted) {
        if (g_camera) {
            Close(give);
            std::printf("[CAMERA] the host's camera is closed\n");
        }
        g_cameraDevice.clear();
        g_retryAt = 0;
        g_saidNone = false;
        return;
    }
    if (g_camera && device != g_cameraDevice) {
        Close(give);
        g_retryAt = 0;
        g_saidNone = false;
    }
    if (!g_camera) {
        if (device == g_cameraDevice && SDL_GetTicks() < g_retryAt) return;
        g_cameraDevice = device;
        g_retryAt = SDL_GetTicks() + 2000;
        // On Windows Media Foundation, cycling the camera subsystem forces re-enumeration of
        // USB cameras plugged in or unplugged after the emulator started.
        if (SDL_WasInit(SDL_INIT_CAMERA)) SDL_QuitSubSystem(SDL_INIT_CAMERA);
        if (!SDL_InitSubSystem(SDL_INIT_CAMERA)) {
            if (!g_saidNone) std::printf("[CAMERA] the host's cameras cannot be used: %s\n", SDL_GetError());
            g_saidNone = true;
            return;
        }
        int count = 0;
        SDL_CameraID* ids = SDL_GetCameras(&count);
        // Selected device name, else VWU_CAMERA env var (substring), else the first camera.
        const char* pick = !device.empty() ? device.c_str() : std::getenv("VWU_CAMERA");
        SDL_CameraID id = 0;
        for (int i = 0; ids && i < count && !id; i++) {
            const char* name = SDL_GetCameraName(ids[i]);
            if (!pick || !*pick || (name && ((!device.empty() && device == name) || (device.empty() && SDL_strcasestr(name, pick))))) id = ids[i];
        }
        SDL_free(ids);
        if (id) {
            SDL_CameraSpec spec{};
            const bool chosen = ChooseSpec(id, spec);
            g_camera = SDL_OpenCamera(id, chosen ? &spec : nullptr);
            g_cameraId = id;
            if (g_camera) {
                std::printf("[CAMERA] the host's camera is open for the GamePad's: %s", SDL_GetCameraName(id));
                if (chosen) std::printf(", %d x %d %s", spec.width, spec.height, SDL_GetPixelFormatName(spec.format));
                std::printf("\n");
                g_lastFrameAt = SDL_GetTicks();
                g_checkAt = g_lastFrameAt + 2000;
                g_saidNone = false;
            }
        }
        if (!g_camera) {
            if (!g_saidNone) std::printf("[CAMERA] no camera on this computer could be opened: the GamePad's camera sees nothing\n");
            g_saidNone = true;
            return;
        }
    }
    if (SDL_GetTicks() >= g_checkAt) {   // unplugged: closed, and looked for again
        g_checkAt = SDL_GetTicks() + 2000;
        int count = 0;
        SDL_CameraID* ids = SDL_GetCameras(&count);
        bool there = false;
        for (int i = 0; ids && i < count; i++) there |= ids[i] == g_cameraId;
        SDL_free(ids);
        if (!there) {
            std::printf("[CAMERA] the host's camera is gone\n");
            Close(give);
            return;
        }
    }
    if (!g_approved) {
        // The person may be asked first (on some systems); until then nothing is seen.
        const SDL_CameraPermissionState state = SDL_GetCameraPermissionState(g_camera);
        if (state == SDL_CAMERA_PERMISSION_STATE_DENIED) {
            std::printf("[CAMERA] the use of the host's camera was refused\n");
            Close(give);
            g_retryAt = ~Uint64(0);   // not asked again until the GamePad's camera is switched off and on
            return;
        }
        if (state != SDL_CAMERA_PERMISSION_STATE_APPROVED) return;
        g_approved = true;
    }
    Uint64 at = 0;
    // The newest frame; older ones are given back unused.
    SDL_Surface* newest = nullptr;
    while (SDL_Surface* frame = SDL_AcquireCameraFrame(g_camera, &at)) {
        if (newest) SDL_ReleaseCameraFrame(g_camera, newest);
        newest = frame;
    }
    if (newest) {
        g_lastFrameAt = SDL_GetTicks();
        Give(newest, give);
        SDL_ReleaseCameraFrame(g_camera, newest);
    } else if (g_lastFrameAt && SDL_GetTicks() - g_lastFrameAt > 4000) {
        std::printf("[CAMERA] the host's camera stopped delivering frames: reopening\n");
        Close(give);
    }
}

} // namespace app
