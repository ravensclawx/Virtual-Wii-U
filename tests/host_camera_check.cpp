// The host's camera for the GamePad's (src/app/camera.cpp), with whatever camera the host has: skipped (77) when
// there is none, as on a build machine. With VWU_CAMERA_BARS=1 the camera is expected to show three upright bars,
// red, green and blue, over a 16:9 picture (as tools make with v4l2loopback and ffmpeg: see ARCHITECTURE.md), so the
// cut to 4:3 and the colours are checked; VWU_CAMERA_PNG=<file> keeps the last picture given.
#include "app/camera.h"
#include "app/png.h"
#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
std::vector<unsigned char> g_picture;
int g_frames = 0, g_dark = 0;
void Give(const unsigned char* rgbx) {
    if (!rgbx) { g_dark++; return; }
    g_picture.assign(rgbx, rgbx + 640 * 480 * 4);
    g_frames++;
}
// Which of red, green, blue is strongest at a place, 0 1 2.
int Strongest(int x, int y) {
    const unsigned char* p = &g_picture[(size_t(y) * 640 + size_t(x)) * 4];
    return p[0] >= p[1] && p[0] >= p[2] ? 0 : p[1] >= p[2] ? 1 : 2;
}
} // namespace

int main() {
    if (!SDL_InitSubSystem(SDL_INIT_CAMERA)) { std::printf("host_camera_check: no camera subsystem (%s): skipped\n", SDL_GetError()); return 77; }
    int count = 0;
    SDL_CameraID* ids = SDL_GetCameras(&count);
    SDL_free(ids);
    if (count == 0) { std::printf("host_camera_check: no camera on this computer: skipped\n"); SDL_Quit(); return 77; }

    const Uint64 until = SDL_GetTicks() + 5000;
    while (SDL_GetTicks() < until && g_frames < 30) {
        app::HostCamera(true, Give);
        SDL_Delay(10);
    }
    app::HostCamera(false, Give);
    int failures = 0;
    if (g_frames == 0) { std::fprintf(stderr, "host_camera_check: no picture in 5 s\n"); failures++; }
    if (g_dark != 1) { std::fprintf(stderr, "host_camera_check: closing gave %d dark pictures, not 1\n", g_dark); failures++; }
    if (g_frames && std::getenv("VWU_CAMERA_PNG")) {
        std::vector<unsigned char> rgba(g_picture);
        app::WritePng(std::getenv("VWU_CAMERA_PNG"), rgba.data(), 640, 480);
    }
    if (g_frames && std::getenv("VWU_CAMERA_BARS")) {
        // 16:9 cut to 4:3: the middle three quarters of the width, so the side bars are 2/9 of it each, not 1/3.
        const int at[3] = { 60, 320, 580 };
        for (int i = 0; i < 3; i++)
            for (int y : { 20, 240, 460 })
                if (Strongest(at[i], y) != i) { std::fprintf(stderr, "host_camera_check: at %d,%d not bar %d\n", at[i], y, i); failures++; }
        // Where red gives way to green: a third of the way across the 16:9 picture, which in the 4:3 cut (from 1/8
        // to 7/8 of it) is (1/3 - 1/8) / (3/4) = 5/18 of the way, x = 178.
        int edge = 0;
        while (edge < 640 && Strongest(edge, 240) == 0) edge++;
        if (edge < 168 || edge > 188) { std::fprintf(stderr, "host_camera_check: red ends at %d, not about 178\n", edge); failures++; }
    }
    std::printf("host_camera_check: %d pictures%s\n", g_frames, failures ? "" : ", passed");
    SDL_Quit();
    return failures ? 1 : 0;
}
