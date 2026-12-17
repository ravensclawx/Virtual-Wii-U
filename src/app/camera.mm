// See camera.h.
#include "app/camera.h"
#import <AVFoundation/AVFoundation.h>
#include <cstdio>
#include <vector>

namespace { void (*g_give)(const unsigned char*) = nullptr; }

@interface VirtualWiiUCameraSink : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@end

@implementation VirtualWiiUCameraSink
// A picture from the Mac's camera (B G R A, any size): cut to 4:3 from the middle and scaled to 640 x 480.
- (void)captureOutput:(AVCaptureOutput*)output didOutputSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection*)connection {
    CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
    if (!image || !g_give) return;
    CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    const int w = int(CVPixelBufferGetWidth(image)), h = int(CVPixelBufferGetHeight(image));
    const size_t stride = CVPixelBufferGetBytesPerRow(image);
    const unsigned char* base = static_cast<const unsigned char*>(CVPixelBufferGetBaseAddress(image));
    static std::vector<unsigned char> out(640 * 480 * 4);
    if (base && w >= 16 && h >= 16) {
        int cw = w, ch = h;
        if (w * 3 > h * 4) cw = h * 4 / 3; else ch = w * 3 / 4;
        const int x0 = (w - cw) / 2, y0 = (h - ch) / 2;
        for (int y = 0; y < 480; y++) {
            const unsigned char* row = base + size_t(y0 + y * ch / 480) * stride;
            unsigned char* q = &out[size_t(y) * 640 * 4];
            for (int x = 0; x < 640; x++, q += 4) {
                const unsigned char* p = row + size_t(x0 + x * cw / 640) * 4;
                q[0] = p[2]; q[1] = p[1]; q[2] = p[0]; q[3] = 255;
            }
        }
        g_give(out.data());
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
}
@end

namespace app {

void HostCamera(bool wanted, void (*give)(const unsigned char*)) {
    static AVCaptureSession* session = nil;
    static VirtualWiiUCameraSink* sink = nil;
    static bool failed = false;
    if (!wanted) {
        if (session) { [session stopRunning]; session = nil; if (g_give) g_give(nullptr); std::printf("[CAMERA] the Mac's camera is closed\n"); }
        return;
    }
    if (session || failed) return;
    g_give = give;
    const AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (status != AVAuthorizationStatusAuthorized) return;
    AVCaptureDevice* device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
    NSError* error = nil;
    AVCaptureDeviceInput* input = device ? [AVCaptureDeviceInput deviceInputWithDevice:device error:&error] : nil;
    AVCaptureSession* s = [[AVCaptureSession alloc] init];
    if ([s canSetSessionPreset:AVCaptureSessionPreset640x480]) s.sessionPreset = AVCaptureSessionPreset640x480;
    AVCaptureVideoDataOutput* output = [[AVCaptureVideoDataOutput alloc] init];
    output.videoSettings = @{ (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA) };
    output.alwaysDiscardsLateVideoFrames = YES;
    if (!sink) sink = [[VirtualWiiUCameraSink alloc] init];
    [output setSampleBufferDelegate:sink queue:dispatch_queue_create("org.virtual-wii-u.camera", DISPATCH_QUEUE_SERIAL)];
    if (!input || ![s canAddInput:input] || ![s canAddOutput:output]) { failed = true; std::printf("[CAMERA] no camera on this Mac could be opened: the GamePad's camera sees nothing\n"); return; }
    [s addInput:input]; [s addOutput:output];
    [s startRunning];
    session = s;
    std::printf("[CAMERA] the Mac's camera is open for the GamePad's\n");
}

} // namespace app
