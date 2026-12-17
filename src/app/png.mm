#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include "app/png.h"

namespace app {


bool WritePng(const std::string& path, const uint8_t* rgba, uint32_t width, uint32_t height) {
    @autoreleasepool {
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGDataProviderRef data = CGDataProviderCreateWithCFData((__bridge CFDataRef)[NSData dataWithBytes:rgba length:size_t(width) * height * 4]);
        CGImageRef image = CGImageCreate(width, height, 8, 32, size_t(width) * 4, space, kCGBitmapByteOrderDefault | (CGBitmapInfo)kCGImageAlphaNoneSkipLast,
                                         data, nullptr, false, kCGRenderingIntentDefault);
        bool ok = false;
        if (image) {
            NSURL* url = [NSURL fileURLWithPath:@(path.c_str())];
            if (CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, (__bridge CFStringRef)UTTypePNG.identifier, 1, nullptr)) {
                CGImageDestinationAddImage(dst, image, nullptr);
                ok = CGImageDestinationFinalize(dst);
                CFRelease(dst);
            }
            CGImageRelease(image);
        }
        CGDataProviderRelease(data);
        CGColorSpaceRelease(space);
        return ok;
    }
}

}
