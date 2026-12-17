#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "remote/wii_remote.h"
#include "console/usb_keyboard.h"
#include "app/window.h"
#include "gamepad/buttons.h"
#include <SDL2/SDL.h>
#include <SDL2/SDL_metal.h>
#include <SDL2/SDL_syswm.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <mutex>
#import <QuartzCore/CAMediaTiming.h>
#import <objc/runtime.h>

namespace app {

namespace {

// The window's stage: a blurred, dimmed copy of what is on screen fills the window behind the toolbar's glass;
// the screens float on it with rounded corners and a soft shadow. Each texture's visible rectangle fills its
// screen; row and slice padding stay outside.
NSString* const kShader = @R"(
#include <metal_stdlib>
using namespace metal;
struct V { float4 pos [[position]]; float2 uv; };
vertex V quad_v(uint vid [[vertex_id]]) {
    V o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.uv = p;
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    return o;
}

float rounded(float2 p, float2 size, float r) {
    float2 q = abs(p - size * 0.5) - (size * 0.5 - r);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

float4 fetch4(texture2d<float> t, sampler s, float2 at, uint2 visible) {
    // Clamp to texel centres so linear filtering cannot blend in padding at the edges.
    float2 pixels = clamp(at, float2(0.5), float2(visible) - 0.5);
    return t.sample(s, pixels / float2(t.get_width(), t.get_height()));
}

float3 blend_pipe(float4 grph, float4 ovl, float grphScale, float ovlScale, uint alphaControl, uint ovlEnabled) {
    if (ovlEnabled == 0u) return grph.rgb;
    uint mode = alphaControl & 3u;
    bool premult = (alphaControl & 0x100u) != 0u;
    bool inv = (alphaControl & 0x10000u) != 0u;
    float wg = grphScale, wo = ovlScale;
    if (mode == 1u) {
        float a = inv ? (1.0 - grph.a) : grph.a;
        wg = premult ? 1.0 : a;
        wo = 1.0 - a;
    } else if (mode == 3u) {
        float a = inv ? (1.0 - ovl.a) : ovl.a;
        wo = premult ? 1.0 : a;
        wg = 1.0 - a;
    }
    return saturate(grph.rgb * wg + ovl.rgb * wo);
}

struct ScreenParams {
    uint2 visible; uint2 ovlVisible;
    float2 size; float radius; float opacity;
    float grphScale; float ovlScale; uint alphaControl; uint ovlEnabled;
};
fragment float4 screen_f(V in [[stage_in]], texture2d<float> t [[texture(0)]], texture2d<float> ovl [[texture(1)]],
                         sampler s [[sampler(0)]], constant ScreenParams& p [[buffer(0)]]) {
    float4 g = fetch4(t, s, in.uv * float2(p.visible), p.visible);
    float4 o = (p.ovlEnabled != 0u) ? fetch4(ovl, s, in.uv * float2(p.ovlVisible), p.ovlVisible) : float4(0.0);
    float3 c = blend_pipe(g, o, p.grphScale, p.ovlScale, p.alphaControl, p.ovlEnabled);
    float a = saturate(0.5 - rounded(in.uv * p.size, p.size, p.radius)) * p.opacity;
    return float4(c * a, a);
}

struct ShadowParams { float2 size; float radius; float opacity; float spread; float strength; };
fragment float4 shadow_f(V in [[stage_in]], constant ShadowParams& p [[buffer(0)]]) {
    float d = rounded(in.uv * (p.size + 2.0 * p.spread) - p.spread, p.size, p.radius);
    float k = saturate(1.0 - d / p.spread);
    return float4(0.0, 0.0, 0.0, p.strength * k * k * p.opacity);
}

// One texel of the small ambient picture: the average of its footprint in the screen.
struct DownParams {
    uint2 visible; uint2 ovlVisible; float2 out;
    float grphScale; float ovlScale; uint alphaControl; uint ovlEnabled;
};
fragment float4 down_f(V in [[stage_in]], texture2d<float> t [[texture(0)]], texture2d<float> ovl [[texture(1)]],
                       sampler s [[sampler(0)]], constant DownParams& p [[buffer(0)]]) {
    float2 step = float2(p.visible) / p.out;
    float2 centre = in.uv * float2(p.visible);
    float2 ostep = float2(p.ovlVisible) / p.out;
    float2 ocentre = in.uv * float2(p.ovlVisible);
    float3 sum = 0.0;
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) {
            float2 d = (float2(x, y) - 1.5) * 0.25;
            float4 g = fetch4(t, s, centre + d * step, p.visible);
            float4 o = (p.ovlEnabled != 0u) ? fetch4(ovl, s, ocentre + d * ostep, p.ovlVisible) : float4(0.0);
            sum += blend_pipe(g, o, p.grphScale, p.ovlScale, p.alphaControl, p.ovlEnabled);
        }
    return float4(sum / 16.0, 1.0);
}

struct AmbientParams { float4 base; float tv; float pad; float light; float immersion; };
float3 blurred(texture2d<float> t, sampler s, float2 uv) {
    float2 texel = 1.0 / float2(t.get_width(), t.get_height());
    float3 c = 0.0;
    float total = 0.0;
    for (int y = -2; y <= 2; ++y)
        for (int x = -2; x <= 2; ++x) {
            float w = exp(-float(x * x + y * y) / 4.5);
            c += t.sample(s, uv + float2(x, y) * texel * 1.25).rgb * w;
            total += w;
        }
    return c / total;
}
fragment float4 ambient_f(V in [[stage_in]], texture2d<float> tv [[texture(0)]], texture2d<float> pad [[texture(1)]],
                          sampler s [[sampler(0)]], constant AmbientParams& p [[buffer(0)]]) {
    float2 uv = (in.uv - 0.5) * 0.86 + 0.5;
    float total = p.tv + p.pad;
    float3 c = p.base.rgb;
    if (total > 0.0) {
        float3 seen = 0.0;
        if (p.tv > 0.0) seen += blurred(tv, s, uv) * p.tv;
        if (p.pad > 0.0) seen += blurred(pad, s, uv) * p.pad;
        seen /= total;
        float l = dot(seen, float3(0.2126, 0.7152, 0.0722));
        // Light: the window's own background, tinted by the screens' colours and barely by their
        // brightness, so a black screen does not turn the window grey. Dark: the screens, dimmed.
        float3 tinted = p.base.rgb + (seen - l) * 0.75 + (l - 0.5) * 0.06;
        float3 dimmed = saturate(mix(float3(l), seen, 1.4)) * 0.42;
        c = mix(p.base.rgb, saturate(p.light > 0.5 ? tinted : dimmed), saturate(total));
    }
    // A touch of noise keeps the soft gradients free of banding.
    float n = fract(sin(dot(in.pos.xy, float2(12.9898, 78.233))) * 43758.5453) - 0.5;
    // Full screen: the stage fades to black around the screens.
    float k = 1.0 - p.immersion;
    return float4((c + n / 255.0) * k * k, 1.0);
}
)";

constexpr double kTvW = 1280, kTvH = 720, kPadW = gamepad::kScreenWidth, kPadH = gamepad::kScreenHeight;
// Stage geometry in points: the margin around the screens, the gap between them, their corner radius.
constexpr double kMargin = 12, kGap = 12, kRadius = 12;
// The transitions follow a critically damped spring (response 0.42 s), as SwiftUI's .smooth does.
constexpr double kSpringResponse = 0.42, kSettle = 0.62;
constexpr uint32_t kAmbientW = 48, kAmbientH = 27;

struct Rect { double x = 0, y = 0, w = 0, h = 0; };
struct Layout { Rect tv, pad; double tvOpacity = 0, padOpacity = 0; bool padOver = true; };

Rect Mix(Rect a, Rect b, double t) {
    return {std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t),
            std::lerp(a.w, b.w, t), std::lerp(a.h, b.h, t)};
}

Rect Scaled(Rect r, double k) {
    return {r.x + r.w * (1 - k) / 2, r.y + r.h * (1 - k) / 2, r.w * k, r.h * k};
}

double Spring(double t) {
    if (t >= kSettle) return 1;
    const double w = 2 * M_PI / kSpringResponse * t;
    return 1 - (1 + w) * std::exp(-w);
}

struct DisplayFrame {
    int width = 0, height = 0;
    double scale = 1;
    bool light = true;
    float base[3] = {0.93f, 0.93f, 0.94f};
    float immersion = 0;
    Layout layout;
};

// Width and height of the screens' stage in the console's pixels, gap excluded.
void StageSize(ViewMode mode, double& w, double& h) {
    if (mode == ViewMode::Tv) { w = kTvW; h = kTvH; }
    else if (mode == ViewMode::GamePad) { w = kPadW; h = kPadH; }
    else { w = kTvW; h = kTvH + kPadH; }
}

double Gap(ViewMode mode) { return mode == ViewMode::Both ? kGap : 0; }

// The window content height that fits `mode` at `width`, below a title bar of `top`.
double ContentHeight(ViewMode mode, double width, double top) {
    double sw, sh;
    StageSize(mode, sw, sh);
    return top + 2 * kMargin + Gap(mode) + (width - 2 * kMargin) * sh / sw;
}

double ContentWidth(ViewMode mode, double height, double top) {
    double sw, sh;
    StageSize(mode, sw, sh);
    return 2 * kMargin + (height - top - 2 * kMargin - Gap(mode)) * sw / sh;
}

// `immersion` (0 in a window, 1 in full screen) takes the margins and the title bar's room away, so the
// screens meet the display's edges.
Layout Fit(ViewMode mode, double w, double h, double top, double immersion = 0) {
    double sw, sh;
    StageSize(mode, sw, sh);
    const double margin = kMargin * (1 - immersion), gap = Gap(mode);
    top *= 1 - immersion;
    const double aw = std::max(1.0, w - 2 * margin), ah = std::max(1.0, h - top - 2 * margin - gap);
    const double k = std::min(aw / sw, ah / sh);
    const double ox = margin + (aw - sw * k) / 2, oy = top + margin + (ah - sh * k) / 2;
    Layout l;
    if (mode == ViewMode::Tv) l.tv = {ox, oy, kTvW * k, kTvH * k};
    if (mode == ViewMode::GamePad) l.pad = {ox, oy, kPadW * k, kPadH * k};
    if (mode == ViewMode::Both) {
        l.tv = {ox, oy, kTvW * k, kTvH * k};
        l.pad = {ox + (kTvW - kPadW) / 2 * k, oy + kTvH * k + gap, kPadW * k, kPadH * k};
    }
    l.tvOpacity = l.tv.w > 0;
    l.padOpacity = l.pad.w > 0;
    return l;
}

// What a screen last showed: the renderer's texture, or our copy of its pixels.
struct Source {
    id<MTLTexture> texture = nil;
    uint32_t width = 0, height = 0;
    id<MTLTexture> ovlTexture = nil;
    uint32_t ovlWidth = 1, ovlHeight = 1;
    float grphScale = 1.0f, ovlScale = 0.0f;
    uint32_t alphaControl = 2u;
    bool ovlEnabled = false;
};

} // namespace

struct Window::Impl {
    SDL_Window* window = nullptr;
    SDL_MetalView view = nullptr;
    NSWindow* host = nil;
    CAMetalLayer* layer = nil;
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLRenderPipelineState> screenPipe = nil, shadowPipe = nil, downPipe = nil, ambientPipe = nil;
    id<MTLSamplerState> sampler = nil;
    id<MTLTexture> tvPixels = nil, padPixels = nil, tvAmbient = nil, padAmbient = nil, blackTex = nil;
    Source tvSource, padSource;
    bool quit = false;
    ViewMode mode = ViewMode::Both;
    // The main thread drives the window and hit testing. Metal consumes one
    // consistent snapshot, even if the next resize arrives during a frame.
    std::mutex displayLock;
    DisplayFrame display;
    bool appearancePending = false; // Main thread only, including while the console is idle.
    Layout layout, from, to;
    NSRect startFrame{}, endFrame{};
    double startTime = 0, nextFrame = 0;
    bool resizing = false, swap = false;
    // While a transition runs, the main thread draws every step in step with the window's frame,
    // and the machine's thread only hands over its pictures.
    std::mutex presentLock;
    std::atomic<bool> animating{false};
    std::atomic<bool> visible{true};
    std::shared_ptr<std::atomic<int>> inFlight = std::make_shared<std::atomic<int>>(0);

    // Live capture state for Input Settings
    bool capturing = false;

    // Full screen: 0 in a window, 1 in full screen, eased between (main thread). The cursor hides while still.
    double immersion = 0, immersionTime = 0, lastPointer = 0;
    bool pointerHidden = false;

    void Immerse() {
        const double now = CACurrentMediaTime();
        const double dt = immersionTime ? std::min(0.1, now - immersionTime) : 0;
        immersionTime = now;
        const double target = (host.styleMask & NSWindowStyleMaskFullScreen) ? 1 : 0;
        if (NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion || std::abs(target - immersion) < 0.002)
            immersion = target;
        else
            immersion += (target - immersion) * (1 - std::exp(-dt / 0.11));   // settles in about half a second
        if (target > 0 && !pointerHidden && now - lastPointer > 2.0 && host.keyWindow) {
            [NSCursor setHiddenUntilMouseMoves:YES];
            pointerHidden = true;
        }
    }

    double TopInset() const {
        const NSRect content = host.contentView.bounds;
        return std::max(0.0, double(NSMaxY(content) - NSMaxY(host.contentLayoutRect)));
    }

    // The frame that shows `mode` at the window's present width, top edge fixed, within the screen.
    NSRect TargetFrame(ViewMode m) const {
        const NSRect visibleArea = host.screen ? host.screen.visibleFrame : NSMakeRect(0, 0, 1440, 900);
        const NSRect frame = host.frame;
        const double chrome = NSHeight(frame) - NSHeight(host.contentView.bounds), top = TopInset();
        double width = std::min<double>(NSWidth(host.contentView.bounds), NSWidth(visibleArea));
        double height = ContentHeight(m, width, top);
        if (height + chrome > NSHeight(visibleArea)) {
            height = NSHeight(visibleArea) - chrome;
            width = ContentWidth(m, height, top);
        }
        NSRect out = NSMakeRect(NSMinX(frame), 0, std::round(width), std::round(height + chrome));
        out.origin.y = std::max(NSMinY(visibleArea), NSMaxY(frame) - NSHeight(out));
        out.origin.x = std::clamp(NSMinX(out), NSMinX(visibleArea), std::max(NSMinX(visibleArea), NSMaxX(visibleArea) - NSWidth(out)));
        return out;
    }

    void Measure() {
        NSView* content = host.contentView;
        const NSSize size = content.bounds.size;
        const NSSize pixels = [content convertSizeToBacking:size];
        Immerse();
        if (!startTime) layout = Fit(mode, size.width, size.height, TopInset(), immersion);
        const double scale = size.width > 0 ? pixels.width / size.width : 1;
        auto scaled = [&](Rect r) { return Rect{r.x * scale, r.y * scale, r.w * scale, r.h * scale}; };
        const bool light = ![[host.effectiveAppearance bestMatchFromAppearancesWithNames:
            @[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]] isEqualToString:NSAppearanceNameDarkAqua];
        __block NSColor* base = nil;
        [host.effectiveAppearance performAsCurrentDrawingAppearance:^{
            base = [NSColor.windowBackgroundColor colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
        }];
        {
            std::lock_guard lock(displayLock);
            display.width = int(pixels.width);
            display.height = int(pixels.height);
            display.scale = scale;
            if (display.light != light) appearancePending = true;
            display.light = light;
            display.immersion = float(immersion);
            if (base) {
                display.base[0] = float(base.redComponent);
                display.base[1] = float(base.greenComponent);
                display.base[2] = float(base.blueComponent);
            }
            display.layout = {scaled(layout.tv), scaled(layout.pad), layout.tvOpacity, layout.padOpacity, layout.padOver};
        }
        visible.store(!(SDL_GetWindowFlags(window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)));
    }

    void Advance() {
        const double now = CACurrentMediaTime();
        if (now < nextFrame) return;
        if (host.inLiveResize || (resizing && (host.styleMask & NSWindowStyleMaskFullScreen))) {
            startTime = 0;
            return;
        }
        nextFrame = now + 1.0 / std::max<NSInteger>(60, host.screen.maximumFramesPerSecond);
        const double elapsed = now - startTime, t = Spring(elapsed);
        if (resizing) {
            const double px = host.backingScaleFactor > 0 ? host.backingScaleFactor : 2;
            auto blend = [&](CGFloat a, CGFloat b) { return std::round(std::lerp(a, b, t) * px) / px; };
            NSRect frame = NSMakeRect(blend(startFrame.origin.x, endFrame.origin.x),
                                      blend(startFrame.origin.y, endFrame.origin.y),
                                      blend(startFrame.size.width, endFrame.size.width),
                                      blend(startFrame.size.height, endFrame.size.height));
            if (t >= 1) frame = endFrame;
            if (!NSEqualRects(frame, host.frame)) [host setFrame:frame display:NO];
        }
        // A screen leaving fades with the motion; one arriving fades in a beat behind it. Between the
        // single screens the one arriving fades in over the other, which stays opaque until covered.
        auto fade = [&](double a, double b) {
            if (swap) return std::lerp(a, b, b < a ? std::clamp((t - 0.55) / 0.45, 0.0, 1.0) : t);
            return std::lerp(a, b, b < a ? std::min(1.0, t * 1.25) : t * t);
        };
        layout = {Mix(from.tv, to.tv, t), Mix(from.pad, to.pad, t),
                  fade(from.tvOpacity, to.tvOpacity), fade(from.padOpacity, to.padOpacity), to.padOver};
        if (t >= 1) startTime = 0;
    }

    void BeginAnimation() {
        std::lock_guard lock(presentLock);
        animating.store(true);
        layer.presentsWithTransaction = YES;
    }

    void EndAnimation() {
        std::lock_guard lock(presentLock);
        layer.presentsWithTransaction = NO;
        animating.store(false);
    }

    id<MTLTexture> MakeTexture(uint32_t w, uint32_t h, MTLTextureUsage usage = MTLTextureUsageShaderRead) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
        td.usage = usage;
        td.storageMode = MTLStorageModePrivate;
        if (usage == MTLTextureUsageShaderRead) td.storageMode = MTLStorageModeShared;
        return [device newTextureWithDescriptor:td];
    }

    id<MTLRenderPipelineState> Pipeline(id<MTLLibrary> lib, NSString* fragment, MTLPixelFormat format, bool blend) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"quad_v"];
        pd.fragmentFunction = [lib newFunctionWithName:fragment];
        pd.colorAttachments[0].pixelFormat = format;
        if (blend) {
            pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        }
        NSError* err = nil;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!state) std::fprintf(stderr, "[WINDOW] pipeline %s: %s\n", fragment.UTF8String, err.localizedDescription.UTF8String);
        return state;
    }

    // Draws the stage from the latest pictures. The caller holds presentLock.
    bool Draw(bool transaction) {
        DisplayFrame frame;
        {
            std::lock_guard lock(displayLock);
            frame = display;
        }
        const int dw = frame.width, dh = frame.height;
        if (dw <= 0 || dh <= 0 || inFlight->load(std::memory_order_relaxed) >= 2) return false;
        const CGSize want = CGSizeMake(dw, dh);
        if (!CGSizeEqualToSize(layer.drawableSize, want)) layer.drawableSize = want;
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) return false;
        {
            auto counter = inFlight;
            counter->fetch_add(1, std::memory_order_relaxed);
            [drawable addPresentedHandler:^(id<MTLDrawable>) { counter->fetch_sub(1, std::memory_order_relaxed); }];
        }
        const Layout& l = frame.layout;
        id<MTLCommandBuffer> cmd = [queue commandBuffer];

        auto weight = [](const Rect& r, double opacity, const Source& s) {
            return s.texture && r.w > 0 ? float(opacity * r.w * r.h) : 0.0f;
        };
        float tvWeight = weight(l.tv, l.tvOpacity, tvSource), padWeight = weight(l.pad, l.padOpacity, padSource);
        const float total = tvWeight + padWeight;
        if (total > 0) { tvWeight /= total; padWeight /= total; }
        auto down = [&](const Source& s, id<MTLTexture> target) {
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = target;
            rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
            struct {
                uint32_t visible[2]; uint32_t ovlVisible[2]; float out[2];
                float grphScale; float ovlScale; uint32_t alphaControl; uint32_t ovlEnabled;
            } dp = {
                {s.width, s.height}, {s.ovlWidth, s.ovlHeight}, {float(kAmbientW), float(kAmbientH)},
                s.grphScale, s.ovlScale, s.alphaControl, s.ovlEnabled ? 1u : 0u
            };
            [enc setRenderPipelineState:downPipe];
            [enc setFragmentTexture:s.texture atIndex:0];
            [enc setFragmentTexture:(s.ovlTexture ? s.ovlTexture : blackTex) atIndex:1];
            [enc setFragmentSamplerState:sampler atIndex:0];
            [enc setFragmentBytes:&dp length:sizeof dp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        };
        if (tvWeight > 0) down(tvSource, tvAmbient);
        if (padWeight > 0) down(padSource, padAmbient);

        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = drawable.texture;
        rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
        [enc setFragmentSamplerState:sampler atIndex:0];

        struct { float base[4]; float tv, pad, light, immersion; } ambient = {
            {frame.base[0], frame.base[1], frame.base[2], 1}, tvWeight, padWeight, frame.light ? 1.0f : 0.0f, frame.immersion};
        [enc setRenderPipelineState:ambientPipe];
        [enc setViewport:(MTLViewport){0, 0, double(dw), double(dh), 0, 1}];
        [enc setFragmentTexture:tvAmbient atIndex:0];
        [enc setFragmentTexture:padAmbient atIndex:1];
        [enc setFragmentBytes:&ambient length:sizeof ambient atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        auto screen = [&](const Rect& r, double opacity, const Source& s) {
            if (r.w < 1 || r.h < 1 || opacity <= 0.001 || !s.texture) return;
            const float radius = float(std::min({kRadius * frame.scale * (1 - frame.immersion), r.w / 2, r.h / 2}));
            const double spread = 22 * frame.scale, drop = 5 * frame.scale;
            struct { float size[2]; float radius, opacity, spread, strength; } shadow = {
                {float(r.w), float(r.h)}, radius, float(opacity * opacity), float(spread),
                (frame.light ? 0.16f : 0.32f) * (1 - frame.immersion)};
            [enc setRenderPipelineState:shadowPipe];
            [enc setViewport:(MTLViewport){r.x - spread, r.y - spread + drop, r.w + 2 * spread, r.h + 2 * spread, 0, 1}];
            [enc setFragmentBytes:&shadow length:sizeof shadow atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            struct {
                uint32_t visible[2]; uint32_t ovlVisible[2];
                float size[2]; float radius, opacity;
                float grphScale, ovlScale; uint32_t alphaControl, ovlEnabled;
            } params = {
                {s.width, s.height}, {s.ovlWidth, s.ovlHeight},
                {float(r.w), float(r.h)}, radius, float(opacity),
                s.grphScale, s.ovlScale, s.alphaControl, s.ovlEnabled ? 1u : 0u
            };
            [enc setRenderPipelineState:screenPipe];
            [enc setViewport:(MTLViewport){r.x, r.y, r.w, r.h, 0, 1}];
            [enc setFragmentTexture:s.texture atIndex:0];
            [enc setFragmentTexture:(s.ovlTexture ? s.ovlTexture : blackTex) atIndex:1];
            [enc setFragmentBytes:&params length:sizeof params atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        };
        if (!l.padOver) screen(l.pad, l.padOpacity, padSource);
        screen(l.tv, l.tvOpacity, tvSource);
        if (l.padOver) screen(l.pad, l.padOpacity, padSource);
        [enc endEncoding];
        if (transaction) {
            [cmd commit];
            [cmd waitUntilScheduled];
            [drawable present];
        } else {
            [cmd presentDrawable:drawable];
            [cmd commit];
        }
        return true;
    }
};

Window::Window() : impl_(new Impl()) {}
Window::~Window() { Shutdown(); delete impl_; }

bool Window::Init(const std::string& title, ViewMode mode, bool hidden) {
    @autoreleasepool {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        std::fprintf(stderr, "[WINDOW] SDL_Init failed: %s\n", SDL_GetError());
        return false;
    }
    impl_->mode = mode;
    double sw, sh;
    StageSize(mode, sw, sh);
    SDL_Rect usable{0, 0, 1440, 900};
    SDL_GetDisplayUsableBounds(0, &usable);
    const double k = 0.85 * std::min({1.0, double(usable.w) / sw, double(usable.h - 60) / sh});
    impl_->window = SDL_CreateWindow(title.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, int(sw * k), int(sh * k),
                                     SDL_WINDOW_METAL | (hidden ? SDL_WINDOW_HIDDEN : SDL_WINDOW_SHOWN) | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!impl_->window) { std::fprintf(stderr, "[WINDOW] SDL_CreateWindow failed: %s\n", SDL_GetError()); return false; }
    SDL_SetWindowMinimumSize(impl_->window, 427, 240);
    impl_->host = (__bridge NSWindow*)NativeWindow();
    if (!impl_->host) { std::fprintf(stderr, "[WINDOW] no native window\n"); return false; }
    // The stage runs under the title bar, so the toolbar's glass floats over it.
    impl_->host.styleMask |= NSWindowStyleMaskFullSizeContentView;
    impl_->host.titlebarAppearsTransparent = YES;
    // Full screen is the screens alone: no toolbar, and no menu bar or Dock at the display's edges. Escape or
    // Control-Command-F leaves it. SDL's window delegate does not answer this; it is added to its class.
    if (id delegate = impl_->host.delegate) {
        IMP options = imp_implementationWithBlock(^NSApplicationPresentationOptions(id, NSWindow*, NSApplicationPresentationOptions proposed) {
            return (proposed & ~(NSApplicationPresentationAutoHideMenuBar | NSApplicationPresentationAutoHideDock))
                | NSApplicationPresentationHideMenuBar | NSApplicationPresentationHideDock;
        });
        class_addMethod([delegate class], @selector(window:willUseFullScreenPresentationOptions:), options, "Q@:@Q");
    }
    NSWindow* host = impl_->host;
    [NSNotificationCenter.defaultCenter addObserverForName:NSWindowWillEnterFullScreenNotification object:host queue:nil
        usingBlock:^(NSNotification*) { host.toolbar.visible = NO; }];
    [NSNotificationCenter.defaultCenter addObserverForName:NSWindowWillExitFullScreenNotification object:host queue:nil
        usingBlock:^(NSNotification*) { host.toolbar.visible = YES; }];
    impl_->view = SDL_Metal_CreateView(impl_->window);
    impl_->layer = impl_->view ? (__bridge CAMetalLayer*)SDL_Metal_GetLayer(impl_->view) : nil;
    impl_->device = MTLCreateSystemDefaultDevice();
    if (!impl_->layer || !impl_->device) { std::fprintf(stderr, "[WINDOW] no Metal device or layer\n"); return false; }
    impl_->layer.device = impl_->device;
    impl_->layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    impl_->layer.framebufferOnly = YES;
    impl_->layer.displaySyncEnabled = NO;
    impl_->queue = [impl_->device newCommandQueue];

    NSError* err = nil;
    id<MTLLibrary> lib = [impl_->device newLibraryWithSource:kShader options:nil error:&err];
    if (!lib) { std::fprintf(stderr, "[WINDOW] shader: %s\n", err.localizedDescription.UTF8String); return false; }
    impl_->screenPipe = impl_->Pipeline(lib, @"screen_f", impl_->layer.pixelFormat, true);
    impl_->shadowPipe = impl_->Pipeline(lib, @"shadow_f", impl_->layer.pixelFormat, true);
    impl_->ambientPipe = impl_->Pipeline(lib, @"ambient_f", impl_->layer.pixelFormat, false);
    impl_->downPipe = impl_->Pipeline(lib, @"down_f", MTLPixelFormatRGBA8Unorm, false);
    if (!impl_->screenPipe || !impl_->shadowPipe || !impl_->ambientPipe || !impl_->downPipe) return false;
    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeMirrorClampToEdge;
    impl_->sampler = [impl_->device newSamplerStateWithDescriptor:sd];
    impl_->tvPixels = impl_->MakeTexture(uint32_t(kTvW), uint32_t(kTvH));
    impl_->padPixels = impl_->MakeTexture(uint32_t(kPadW), uint32_t(kPadH));
    const auto target = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    impl_->tvAmbient = impl_->MakeTexture(kAmbientW, kAmbientH, target);
    impl_->padAmbient = impl_->MakeTexture(kAmbientW, kAmbientH, target);
    impl_->blackTex = impl_->MakeTexture(1, 1);
    if (impl_->blackTex) {
        const uint8_t zero[4] = {0, 0, 0, 0};
        [impl_->blackTex replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:zero bytesPerRow:4];
    }
    if (!impl_->queue || !impl_->sampler || !impl_->tvPixels || !impl_->padPixels || !impl_->tvAmbient || !impl_->padAmbient || !impl_->blackTex)
        return false;

    Reshape();
    return true;
    }
}

void Window::Shutdown() {
    if (!impl_->window) return;
    @autoreleasepool {
        std::lock_guard lock(impl_->presentLock);
        impl_->tvSource = impl_->padSource = {};
        impl_->tvPixels = impl_->padPixels = impl_->tvAmbient = impl_->padAmbient = impl_->blackTex = nil;
        impl_->screenPipe = impl_->shadowPipe = impl_->downPipe = impl_->ambientPipe = nil;
        impl_->sampler = nil; impl_->queue = nil; impl_->layer = nil; impl_->device = nil; impl_->host = nil;
    }
    if (impl_->view) { SDL_Metal_DestroyView(impl_->view); impl_->view = nullptr; }
    SDL_DestroyWindow(impl_->window);
    impl_->window = nullptr;
    SDL_Quit();
}

void Window::SetInputConfig(const InputConfig& cfg) {
    inputCfg_ = cfg;
    remote::TheHands().nunchuk.store(inputCfg_.remote.nunchuk);
}

void Window::SetCaptureActive(bool active) {
    impl_->capturing = active;
    if (active) console::TheUsbKeyboard().ReleaseAll();
}

void Window::SetUsbKeyboard(bool enabled) {
    if (usbKeyboard_ == enabled) return;
    usbKeyboard_ = enabled;
    if (!enabled) console::TheUsbKeyboard().ReleaseAll();
}

void* Window::NativeWindow() const {
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    return (impl_->window && SDL_GetWindowWMInfo(impl_->window, &info)) ? (__bridge void*)info.info.cocoa.window : nullptr;
}

bool Window::Visible() const { return impl_->visible.load(std::memory_order_relaxed); }

void Window::Show(bool visible) {
    if (visible) { SDL_ShowWindow(impl_->window); SDL_RaiseWindow(impl_->window); }
    else SDL_HideWindow(impl_->window);
}
ViewMode Window::GetViewMode() const { return impl_->mode; }

void Window::Reshape() {
    auto& a = *impl_;
    if (!a.host) return;
    if (!(a.host.styleMask & NSWindowStyleMaskFullScreen) && !a.host.zoomed) {
        const NSRect frame = a.TargetFrame(a.mode);
        if (!NSEqualRects(frame, a.host.frame)) [a.host setFrame:frame display:NO];
    }
    a.startTime = 0;
    a.Measure();
    // Until the console's first picture, the stage is the window's own background, not an empty layer.
    std::lock_guard lock(a.presentLock);
    if (!a.animating.load()) a.Draw(false);
}

void Window::SetViewMode(ViewMode mode) {
    if (!impl_->window || mode == GetViewMode()) return;
    auto& a = *impl_;
    NSWindow* host = a.host;
    a.from = a.layout;
    a.startFrame = a.endFrame = host.frame;
    a.resizing = !(SDL_GetWindowFlags(a.window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_MAXIMIZED))
        && !(host.styleMask & NSWindowStyleMaskFullScreen) && !host.inLiveResize;
    NSSize size = host.contentView.bounds.size;
    if (a.resizing) {
        a.endFrame = a.TargetFrame(mode);
        size = [host contentRectForFrameRect:a.endFrame].size;
    }
    a.to = Fit(mode, size.width, size.height, a.TopInset(), a.immersion);
    // The screen that stays glides to its new place. One leaving recedes and fades out; one arriving
    // grows into its place from slightly smaller. Between the two single screens, the one leaving
    // grows slightly as it goes, so the change reads as one moving through the other.
    const bool swap = a.swap = mode != ViewMode::Both && a.mode != ViewMode::Both;
    a.to.padOver = mode != ViewMode::Tv || !swap;
    auto settle = [&](Rect& fromRect, double& fromOpacity, Rect& toRect, double& toOpacity) {
        if (toRect.w <= 0) {
            toRect = Scaled(fromRect.w > 0 ? fromRect : Rect{}, swap ? 1.02 : 0.94);
            toOpacity = 0;
        }
        if (fromRect.w <= 0) {
            fromRect = Scaled(toRect, swap ? 0.97 : 0.94);
            fromOpacity = 0;
        }
    };
    settle(a.from.tv, a.from.tvOpacity, a.to.tv, a.to.tvOpacity);
    settle(a.from.pad, a.from.padOpacity, a.to.pad, a.to.padOpacity);
    a.mode = mode;
    a.nextFrame = 0;
    a.startTime = CACurrentMediaTime();
    if (!host.visible || NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion) {
        a.startTime = 0;
        if (a.resizing) [host setFrame:a.endFrame display:NO];
    } else {
        a.BeginAnimation();
    }
    a.Measure();
}

bool Window::PumpEvents() {
    @autoreleasepool {
    if (!impl_->window) return false;
    SDL_WaitEventTimeout(nullptr, 4);
    const bool focused = (SDL_GetWindowFlags(impl_->window) & SDL_WINDOW_INPUT_FOCUS) != 0;
    const bool command = (SDL_GetModState() & KMOD_GUI) != 0;
    const bool routeToUsbKbd = usbKeyboard_ && focused && !command && !impl_->capturing;
    if (!routeToUsbKbd && usbKeyboard_) console::TheUsbKeyboard().ReleaseAll();
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) impl_->quit = true;
        if (ev.type == SDL_MOUSEMOTION || ev.type == SDL_MOUSEBUTTONDOWN) {
            impl_->lastPointer = CACurrentMediaTime();
            impl_->pointerHidden = false;
        }
        if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_CLOSE) impl_->quit = true;
        if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST && usbKeyboard_) {
            console::TheUsbKeyboard().ReleaseAll();
        }
        if (ev.type == SDL_KEYDOWN && !ev.key.repeat && focused && !command && !impl_->capturing) {
            if (ev.key.keysym.sym == SDLK_F12) { consoleSync_ = true; continue; }
            // Escape leaves full screen, as in the system's players (unless it is the console's keyboard's key).
            if (ev.key.keysym.sym == SDLK_ESCAPE && !routeToUsbKbd && (impl_->host.styleMask & NSWindowStyleMaskFullScreen)) {
                [impl_->host toggleFullScreen:nil];
                continue;
            }
            if (routeToUsbKbd) {
                const int sc = int(ev.key.keysym.scancode);
                if (sc >= 0x04 && sc <= 0xE7 && sc != SDL_SCANCODE_LGUI && sc != SDL_SCANCODE_RGUI)
                    console::TheUsbKeyboard().SetKey(uint8_t(sc), true);
            }
        }
        if (ev.type == SDL_KEYUP && usbKeyboard_) {
            const int sc = int(ev.key.keysym.scancode);
            if (sc >= 0x04 && sc <= 0xE7 && sc != SDL_SCANCODE_LGUI && sc != SDL_SCANCODE_RGUI)
                console::TheUsbKeyboard().SetKey(uint8_t(sc), false);
        }
    }
    const bool animating = impl_->animating.load();
    if (animating && impl_->startTime) impl_->Advance();
    impl_->Measure();
    // Repaint the cached screens even when the guest is not producing frames.
    // Retry on the next poll if Metal has no free drawable yet.
    if ((animating || impl_->appearancePending) && impl_->visible.load()) {
        std::lock_guard lock(impl_->presentLock);
        if (impl_->Draw(animating)) impl_->appearancePending = false;
    }
    if (animating && !impl_->startTime) impl_->EndAnimation();

    const uint8_t* ks = focused && !command && !impl_->capturing && !usbKeyboard_ ? SDL_GetKeyboardState(nullptr) : nullptr;
    const auto& keys = inputCfg_.For(inputCfg_.active).keys;
    auto pressed = [&](int index) {
        const int sc = keys[size_t(index)];
        return ks && sc > 0 && sc < SDL_NUM_SCANCODES && ks[sc];
    };

    // ---- 1. Wii U GamePad
    gamepad::Input in{};
    if (inputCfg_.active == EmulatedController::GamePad) {
        uint32_t b = 0;
        static const struct { int idx; uint32_t bit; } map[] = {
            {pad_ctrl::A, GAMEPAD_BUTTON_A}, {pad_ctrl::B, GAMEPAD_BUTTON_B},
            {pad_ctrl::X, GAMEPAD_BUTTON_X}, {pad_ctrl::Y, GAMEPAD_BUTTON_Y},
            {pad_ctrl::L, GAMEPAD_BUTTON_L}, {pad_ctrl::R, GAMEPAD_BUTTON_R},
            {pad_ctrl::ZL, GAMEPAD_BUTTON_ZL}, {pad_ctrl::ZR, GAMEPAD_BUTTON_ZR},
            {pad_ctrl::Plus, GAMEPAD_BUTTON_PLUS}, {pad_ctrl::Minus, GAMEPAD_BUTTON_MINUS},
            {pad_ctrl::Home, GAMEPAD_BUTTON_HOME},
            {pad_ctrl::DpadUp, GAMEPAD_BUTTON_UP}, {pad_ctrl::DpadDown, GAMEPAD_BUTTON_DOWN},
            {pad_ctrl::DpadLeft, GAMEPAD_BUTTON_LEFT}, {pad_ctrl::DpadRight, GAMEPAD_BUTTON_RIGHT},
        };
        for (const auto& m : map) if (pressed(m.idx)) b |= m.bit;
        in.buttons = uint16_t(b);
        in.lx = (pressed(pad_ctrl::LStickRight) - pressed(pad_ctrl::LStickLeft));
        in.ly = (pressed(pad_ctrl::LStickUp) - pressed(pad_ctrl::LStickDown));
        in.rx = (pressed(pad_ctrl::RStickRight) - pressed(pad_ctrl::RStickLeft));
        in.ry = (pressed(pad_ctrl::RStickUp) - pressed(pad_ctrl::RStickDown));
        in.l3 = pressed(pad_ctrl::LStickClick);
        in.r3 = pressed(pad_ctrl::RStickClick);
        in.power = pressed(pad_ctrl::Power);

        const bool tvNow = pressed(pad_ctrl::Tv);
        const bool syncNow = pressed(pad_ctrl::Sync);
        const bool vdNow = pressed(pad_ctrl::VolDown);
        const bool vuNow = pressed(pad_ctrl::VolUp);
        if (tvNow && !prevPadTv_) padTv_ = true;
        if (syncNow && !prevPadSync_) padSync_ = true;
        if (vdNow && !prevVolDown_) volumeSteps_--;
        if (vuNow && !prevVolUp_) volumeSteps_++;
        prevPadTv_ = tvNow; prevPadSync_ = syncNow; prevVolDown_ = vdNow; prevVolUp_ = vuNow;

    } else {
        prevPadSync_ = prevPadTv_ = prevVolDown_ = prevVolUp_ = false;
    }

    // ---- 2. Wii U Pro Controller
    {
        uint32_t pb = 0;
        int stick[4] = { 0, 0, 0, 0 };
        if (inputCfg_.active == EmulatedController::ProController) {
            static const struct { int idx; uint32_t bit; } map[] = {
                {pro_ctrl::A, remote::kProA}, {pro_ctrl::B, remote::kProB},
                {pro_ctrl::X, remote::kProX}, {pro_ctrl::Y, remote::kProY},
                {pro_ctrl::L, remote::kProL}, {pro_ctrl::R, remote::kProR},
                {pro_ctrl::ZL, remote::kProZL}, {pro_ctrl::ZR, remote::kProZR},
                {pro_ctrl::Plus, remote::kProPlus}, {pro_ctrl::Minus, remote::kProMinus},
                {pro_ctrl::Home, remote::kProHome},
                {pro_ctrl::DpadUp, remote::kProUp}, {pro_ctrl::DpadDown, remote::kProDown},
                {pro_ctrl::DpadLeft, remote::kProLeft}, {pro_ctrl::DpadRight, remote::kProRight},
                {pro_ctrl::LStickClick, remote::kProL3}, {pro_ctrl::RStickClick, remote::kProR3},
            };
            for (const auto& m : map) if (pressed(m.idx)) pb |= m.bit;
            stick[0] = (pressed(pro_ctrl::LStickRight) - pressed(pro_ctrl::LStickLeft)) * 1000;
            stick[1] = (pressed(pro_ctrl::LStickUp) - pressed(pro_ctrl::LStickDown)) * 1000;
            stick[2] = (pressed(pro_ctrl::RStickRight) - pressed(pro_ctrl::RStickLeft)) * 1000;
            stick[3] = (pressed(pro_ctrl::RStickUp) - pressed(pro_ctrl::RStickDown)) * 1000;
        }
        remote::Hands& pro = remote::TheHands(remote::Kind::Pro);
        if (pb != proButtons_) { pro.pro.store((pro.pro.load() & ~proButtons_) | pb); proButtons_ = pb; }
        const bool away = stick[0] || stick[1] || stick[2] || stick[3];
        if (away || proSticks_) { pro.lx.store(stick[0]); pro.ly.store(stick[1]); pro.rx.store(stick[2]); pro.ry.store(stick[3]); }
        proSticks_ = away;
    }

    // ---- 3. Mouse: GamePad touch + Wii Remote IR pointer
    // The stage's own coordinates (points, from the top left of the window, title bar included).
    const uint32_t mouse = SDL_GetMouseState(nullptr, nullptr);
    NSView* content = impl_->host.contentView;
    const NSPoint point = [content convertPoint:impl_->host.mouseLocationOutsideOfEventStream fromView:nil];
    const double mx = point.x, my = content.isFlipped ? point.y : NSHeight(content.bounds) - point.y;
    const Rect pad = impl_->layout.padOpacity >= 0.5 ? impl_->layout.pad : Rect{};
    if (focused && (mouse & SDL_BUTTON(SDL_BUTTON_LEFT)) && pad.w > 0) {
        const double x = (mx - pad.x) * kPadW / pad.w, y = (my - pad.y) * kPadH / pad.h;
        if (x >= 0 && x < kPadW && y >= 0 && y < kPadH) { in.touch = true; in.tx = int(x); in.ty = int(y); }
    }

    // ---- 4. Wii Remote, Nunchuk, mouse pointer and shake
    {
        const auto& cfg = inputCfg_.remote;
        remote::Hands& hands = remote::TheHands();

        uint32_t rb = 0;
        int nx = 0, ny = 0;
        if (inputCfg_.active == EmulatedController::WiiRemote) {
            static const struct { int idx; uint32_t bit; } map[] = {
                {remote_ctrl::A, remote::kA}, {remote_ctrl::B, remote::kB},
                {remote_ctrl::One, remote::kOne}, {remote_ctrl::Two, remote::kTwo},
                {remote_ctrl::Plus, remote::kPlus}, {remote_ctrl::Minus, remote::kMinus},
                {remote_ctrl::Home, remote::kHome},
                {remote_ctrl::DpadUp, remote::kUp}, {remote_ctrl::DpadDown, remote::kDown},
                {remote_ctrl::DpadLeft, remote::kLeft}, {remote_ctrl::DpadRight, remote::kRight},
                {remote_ctrl::NunchukC, remote::kC}, {remote_ctrl::NunchukZ, remote::kZ},
            };
            for (const auto& m : map) if (pressed(m.idx)) rb |= m.bit;
            nx = (pressed(remote_ctrl::NunchukRight) - pressed(remote_ctrl::NunchukLeft)) * 1000;
            ny = (pressed(remote_ctrl::NunchukUp) - pressed(remote_ctrl::NunchukDown)) * 1000;

            const bool shake = pressed(remote_ctrl::Shake);
            if (shake) {
                shakePhase_ = (shakePhase_ + 1) & 7;
                const int sgn = (shakePhase_ < 4) ? 1 : -1;
                hands.ax.store(sgn * 2200);
                hands.ay.store(0);
                hands.az.store(1000);
                remoteTilted_ = true;
            }
        }
        if (remoteTilted_ && (inputCfg_.active != EmulatedController::WiiRemote || !pressed(remote_ctrl::Shake))) {
            hands.ax.store(0); hands.ay.store(0); hands.az.store(1000);
            remoteTilted_ = false;
        }

        if (inputCfg_.active == EmulatedController::WiiRemote && cfg.mousePointer) {
            const Rect tv = impl_->layout.tvOpacity >= 0.5 ? impl_->layout.tv : Rect{};
            const bool overTv = focused && tv.w > 0 && mx >= tv.x && mx < tv.x + tv.w && my >= tv.y && my < tv.y + tv.h;
            const bool overPad = !overTv && focused && pad.w > 0 && mx >= pad.x && mx < pad.x + pad.w && my >= pad.y && my < pad.y + pad.h &&
                                 hands.gamePadLights.load(std::memory_order_relaxed);
            const bool over = overTv || overPad;
            const Rect at = overPad ? pad : tv;
            hands.atGamePad.store(overPad);
            hands.pointX.store(over ? int((mx - at.x) * 1000 / at.w) : -1);
            hands.pointY.store(over ? int((my - at.y) * 1000 / at.h) : -1);
            if (over) {
                if (mouse & SDL_BUTTON(SDL_BUTTON_LEFT)) rb |= remote::kA;
                if (mouse & SDL_BUTTON(SDL_BUTTON_RIGHT)) rb |= remote::kB;
            }
        } else {
            hands.pointX.store(-1);
            hands.pointY.store(-1);
        }

        if (rb != remoteButtons_) { hands.buttons.store((hands.buttons.load() & ~remoteButtons_) | rb); remoteButtons_ = rb; }
        const bool stickAway = nx != 0 || ny != 0;
        if (stickAway || remoteStick_) { hands.nx.store(nx); hands.ny.store(ny); }
        remoteStick_ = stickAway;
    }

    input_ = in;
    return !impl_->quit;
}
}

void Window::Present(Screen tv, Screen pad) {
    if (!impl_->window) return;
    @autoreleasepool {
        std::lock_guard lock(impl_->presentLock);
        if (!impl_->queue) return;
        Layout l;
        {
            std::lock_guard displayLock(impl_->displayLock);
            l = impl_->display.layout;
        }
        // A screen out of sight keeps its last picture rather than copying pixels nobody sees.
        auto take = [&](const Screen& s, const Rect& r, id<MTLTexture> pixels, uint32_t w, uint32_t h,
                        Source& source) {
            if (s.poweredOff) {
                source = {impl_->blackTex, 1, 1};
                return;
            }
            if (s.texture) {
                id<MTLTexture> tex = (__bridge id<MTLTexture>)s.texture;
                id<MTLTexture> ovl = s.ovlTexture ? (__bridge id<MTLTexture>)s.ovlTexture : nil;
                uint32_t sw = std::min<uint32_t>(s.width ? s.width : w, uint32_t(tex.width));
                uint32_t sh = std::min<uint32_t>(s.height ? s.height : h, uint32_t(tex.height));
                uint32_t ow = ovl ? std::min<uint32_t>(s.ovlWidth ? s.ovlWidth : uint32_t(ovl.width), uint32_t(ovl.width)) : 1u;
                uint32_t oh = ovl ? std::min<uint32_t>(s.ovlHeight ? s.ovlHeight : uint32_t(ovl.height), uint32_t(ovl.height)) : 1u;
                source = {tex, sw, sh, ovl, ow, oh, s.grphScale, s.ovlScale, s.alphaControl, s.ovlEnabled};
            } else if ((r.w > 0 || source.texture == impl_->blackTex) && s.pixels && s.width == w && s.height == h) {
                [pixels replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:s.pixels bytesPerRow:w * 4u];
                source = {pixels, w, h, nil, 1u, 1u, 1.0f, 0.0f, 2u, false};
            }
        };
        take(tv, l.tv, impl_->tvPixels, uint32_t(kTvW), uint32_t(kTvH), impl_->tvSource);
        take(pad, l.pad, impl_->padPixels, uint32_t(kPadW), uint32_t(kPadH), impl_->padSource);
        if (impl_->animating.load() || !impl_->visible.load(std::memory_order_relaxed)) return;
        impl_->Draw(false);
    }
}

} // namespace app
