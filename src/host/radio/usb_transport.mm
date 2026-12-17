#import <CoreFoundation/CoreFoundation.h>
#import <IOKit/IOCFPlugIn.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/usb/IOUSBLib.h>
#include "host/radio/usb_transport.h"
#include <cstdio>
#include <cstring>
#include <mutex>

namespace host::radio {

namespace {

std::string CfStringToUtf8(CFTypeRef ref) {
    if (!ref || CFGetTypeID(ref) != CFStringGetTypeID()) return {};
    CFStringRef s = static_cast<CFStringRef>(ref);
    CFIndex len = CFStringGetLength(s);
    CFIndex maxSize = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string out(size_t(maxSize), '\0');
    if (!CFStringGetCString(s, out.data(), maxSize, kCFStringEncodingUTF8)) return {};
    out.resize(std::strlen(out.c_str()));
    return out;
}

uint32_t CfNumberToU32(CFTypeRef ref, uint32_t def = 0) {
    if (!ref || CFGetTypeID(ref) != CFNumberGetTypeID()) return def;
    int64_t v = 0;
    if (!CFNumberGetValue(static_cast<CFNumberRef>(ref), kCFNumberSInt64Type, &v)) return def;
    return uint32_t(v);
}

UsbSpeed MapSpeed(UInt8 s) {
    switch (s) {
        case kUSBDeviceSpeedLow:   return UsbSpeed::Low;
        case kUSBDeviceSpeedFull:  return UsbSpeed::Full;
        case kUSBDeviceSpeedHigh:  return UsbSpeed::High;
        case kUSBDeviceSpeedSuper:
        case kUSBDeviceSpeedSuperPlus:
            return UsbSpeed::Super;
        default: return UsbSpeed::Unknown;
    }
}

} // namespace

std::vector<UsbDeviceInfo> EnumerateUsbDevices() {
    std::vector<UsbDeviceInfo> list;
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    if (!match) return list;

    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) return list;

    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        CFMutableDictionaryRef props = nullptr;
        if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
            UsbDeviceInfo info;
            info.vid = uint16_t(CfNumberToU32(CFDictionaryGetValue(props, CFSTR(kUSBVendorID))));
            info.pid = uint16_t(CfNumberToU32(CFDictionaryGetValue(props, CFSTR(kUSBProductID))));
            info.locationId = CfNumberToU32(CFDictionaryGetValue(props, CFSTR(kUSBDevicePropertyLocationID)));
            info.speed = MapSpeed(UInt8(CfNumberToU32(CFDictionaryGetValue(props, CFSTR(kUSBDevicePropertySpeed)))));
            info.product = CfStringToUtf8(CFDictionaryGetValue(props, CFSTR("USB Product Name")));
            if (info.product.empty()) info.product = CfStringToUtf8(CFDictionaryGetValue(props, CFSTR("kUSBProductString")));
            info.vendor = CfStringToUtf8(CFDictionaryGetValue(props, CFSTR("USB Vendor Name")));
            if (info.vendor.empty()) info.vendor = CfStringToUtf8(CFDictionaryGetValue(props, CFSTR("kUSBVendorString")));
            if (info.vid != 0 && info.pid != 0) list.push_back(std::move(info));
            CFRelease(props);
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(iter);
    return list;
}

struct UsbTransport::Impl {
    IOUSBDeviceInterface300** dev = nullptr;
    IOUSBInterfaceInterface300** intf = nullptr;
    UsbSpeed speed = UsbSpeed::Unknown;
    std::vector<UsbPipeInfo> pipes;
    std::mutex ctrlMutex;
    std::mutex txMutex[16];
    bool open = false;
};

UsbTransport::UsbTransport() : impl_(std::make_unique<Impl>()) {}
UsbTransport::~UsbTransport() { Close(); }

bool UsbTransport::Open(uint16_t vid, uint16_t pid, uint32_t locationId, std::string& error) {
    Close();

    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    if (!match) { error = "IOServiceMatching failed"; return false; }
    int32_t v = vid, p = pid;
    CFNumberRef vref = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
    CFNumberRef pref = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &p);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), vref);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), pref);
    CFRelease(vref);
    CFRelease(pref);

    io_iterator_t iter = 0;
    kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter);
    if (kr != KERN_SUCCESS) {
        error = "USB enumeration failed";
        return false;
    }

    io_service_t chosen = 0;
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        if (locationId == 0) {
            chosen = svc;
            break;
        }
        CFTypeRef locRef = IORegistryEntryCreateCFProperty(svc, CFSTR(kUSBDevicePropertyLocationID), kCFAllocatorDefault, 0);
        uint32_t loc = CfNumberToU32(locRef);
        if (locRef) CFRelease(locRef);
        if (loc == locationId) {
            chosen = svc;
            break;
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(iter);

    if (!chosen) {
        error = "USB Wi-Fi adapter not found";
        return false;
    }

    IOCFPlugInInterface** plug = nullptr;
    SInt32 score = 0;
    kr = IOCreatePlugInInterfaceForService(chosen, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
    IOObjectRelease(chosen);
    if (kr != KERN_SUCCESS || !plug) {
        error = "Failed to create IOKit USB device plugin";
        return false;
    }

    IOUSBDeviceInterface300** dev = nullptr;
    HRESULT hr = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID300), reinterpret_cast<LPVOID*>(&dev));
    (*plug)->Release(plug);
    if (hr != S_OK || !dev) {
        error = "Failed to query IOUSBDeviceInterface300";
        return false;
    }

    kr = (*dev)->USBDeviceOpenSeize(dev);
    if (kr != KERN_SUCCESS) kr = (*dev)->USBDeviceOpen(dev);
    if (kr != KERN_SUCCESS) {
        (*dev)->Release(dev);
        error = "Could not open USB device exclusively (in use by another process or driver)";
        return false;
    }

    UInt8 spd = 0;
    (*dev)->GetDeviceSpeed(dev, &spd);
    impl_->speed = MapSpeed(spd);

    // Ensure configuration 1 is active (some hubs leave vendor devices unconfigured)
    UInt8 curCfg = 0;
    (*dev)->GetConfiguration(dev, &curCfg);
    if (curCfg == 0) {
        IOUSBConfigurationDescriptorPtr cfgDesc = nullptr;
        if ((*dev)->GetConfigurationDescriptorPtr(dev, 0, &cfgDesc) == KERN_SUCCESS && cfgDesc) {
            (*dev)->SetConfiguration(dev, cfgDesc->bConfigurationValue);
        }
    }

    IOUSBFindInterfaceRequest ireq{};
    ireq.bInterfaceClass = kIOUSBFindInterfaceDontCare;
    ireq.bInterfaceSubClass = kIOUSBFindInterfaceDontCare;
    ireq.bInterfaceProtocol = kIOUSBFindInterfaceDontCare;
    ireq.bAlternateSetting = kIOUSBFindInterfaceDontCare;

    io_iterator_t iiter = 0;
    kr = (*dev)->CreateInterfaceIterator(dev, &ireq, &iiter);
    if (kr != KERN_SUCCESS) {
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        error = "Failed to iterate USB interfaces";
        return false;
    }

    io_service_t isvc = IOIteratorNext(iiter);
    IOObjectRelease(iiter);
    if (!isvc) {
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        error = "USB Wi-Fi adapter exposes no interface";
        return false;
    }

    IOCFPlugInInterface** iplug = nullptr;
    kr = IOCreatePlugInInterfaceForService(isvc, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &iplug, &score);
    IOObjectRelease(isvc);
    if (kr != KERN_SUCCESS || !iplug) {
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        error = "Failed to create USB interface plugin";
        return false;
    }

    IOUSBInterfaceInterface300** intf = nullptr;
    hr = (*iplug)->QueryInterface(iplug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), reinterpret_cast<LPVOID*>(&intf));
    (*iplug)->Release(iplug);
    if (hr != S_OK || !intf) {
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        error = "Failed to query IOUSBInterfaceInterface300";
        return false;
    }

    kr = (*intf)->USBInterfaceOpenSeize(intf);
    if (kr != KERN_SUCCESS) kr = (*intf)->USBInterfaceOpen(intf);
    if (kr != KERN_SUCCESS) {
        (*intf)->Release(intf);
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        error = "Could not claim USB Wi-Fi interface";
        return false;
    }

    UInt8 nEp = 0;
    (*intf)->GetNumEndpoints(intf, &nEp);
    impl_->pipes.clear();
    for (UInt8 p = 1; p <= nEp; p++) {
        UInt8 dir = 0, num = 0, xfer = 0, iv = 0;
        UInt16 mps = 0;
        if ((*intf)->GetPipeProperties(intf, p, &dir, &num, &xfer, &mps, &iv) == KERN_SUCCESS) {
            UsbPipeInfo pi;
            pi.pipeRef = p;
            pi.isIn = (dir == kUSBIn);
            pi.epAddr = uint8_t((pi.isIn ? 0x80u : 0x00u) | (num & 0x0Fu));
            pi.xferType = xfer;
            pi.maxPacket = mps;
            pi.interval = iv;
            impl_->pipes.push_back(pi);
        }
    }

    impl_->dev = dev;
    impl_->intf = intf;
    impl_->open = true;
    return true;
}

void UsbTransport::Close() {
    if (!impl_) return;
    impl_->open = false;
    if (impl_->intf) {
        for (const auto& p : impl_->pipes) (*impl_->intf)->AbortPipe(impl_->intf, p.pipeRef);
        (*impl_->intf)->USBInterfaceClose(impl_->intf);
        (*impl_->intf)->Release(impl_->intf);
        impl_->intf = nullptr;
    }
    if (impl_->dev) {
        (*impl_->dev)->USBDeviceClose(impl_->dev);
        (*impl_->dev)->Release(impl_->dev);
        impl_->dev = nullptr;
    }
    impl_->pipes.clear();
}

bool UsbTransport::IsOpen() const { return impl_ && impl_->open; }
UsbSpeed UsbTransport::Speed() const { return impl_ ? impl_->speed : UsbSpeed::Unknown; }
const std::vector<UsbPipeInfo>& UsbTransport::Pipes() const { return impl_->pipes; }

uint8_t UsbTransport::FindBulkPipe(bool isIn, uint8_t epNum) const {
    for (const auto& p : impl_->pipes) {
        if (p.xferType != kUSBBulk || p.isIn != isIn) continue;
        if (epNum == 0 || (p.epAddr & 0x0Fu) == (epNum & 0x0Fu)) return p.pipeRef;
    }
    return 0;
}

bool UsbTransport::ControlRead(uint8_t reqType, uint8_t req, uint16_t value, uint16_t index,
                               void* out, uint16_t len, uint32_t timeoutMs) {
    if (!IsOpen()) return false;
    std::lock_guard<std::mutex> lk(impl_->ctrlMutex);
    if (!impl_->open || !impl_->dev) return false;
    IOUSBDevRequestTO r{};
    r.bmRequestType = reqType;
    r.bRequest = req;
    r.wValue = value;
    r.wIndex = index;
    r.wLength = len;
    r.pData = out;
    r.noDataTimeout = timeoutMs;
    r.completionTimeout = timeoutMs;
    kern_return_t kr = (*impl_->dev)->DeviceRequestTO(impl_->dev, &r);
    return kr == KERN_SUCCESS;
}

bool UsbTransport::ControlWrite(uint8_t reqType, uint8_t req, uint16_t value, uint16_t index,
                                const void* in, uint16_t len, uint32_t timeoutMs) {
    if (!IsOpen()) return false;
    std::lock_guard<std::mutex> lk(impl_->ctrlMutex);
    if (!impl_->open || !impl_->dev) return false;
    IOUSBDevRequestTO r{};
    r.bmRequestType = reqType;
    r.bRequest = req;
    r.wValue = value;
    r.wIndex = index;
    r.wLength = len;
    r.pData = const_cast<void*>(in);
    r.noDataTimeout = timeoutMs;
    r.completionTimeout = timeoutMs;
    kern_return_t kr = (*impl_->dev)->DeviceRequestTO(impl_->dev, &r);
    return kr == KERN_SUCCESS;
}

int UsbTransport::BulkRead(uint8_t pipeRef, void* buf, uint32_t len, uint32_t timeoutMs) {
    if (!IsOpen() || !impl_->intf || pipeRef == 0) return -1;
    UInt32 got = len;
    kern_return_t kr = (*impl_->intf)->ReadPipeTO(impl_->intf, pipeRef, buf, &got, timeoutMs, timeoutMs);
    if (kr == KERN_SUCCESS) return int(got);
    if (kr == kIOUSBTransactionTimeout) return 0;
    if (kr == kIOUSBPipeStalled) {
        (*impl_->intf)->ClearPipeStallBothEnds(impl_->intf, pipeRef);
        return 0;
    }
    return -1;
}

int UsbTransport::BulkWrite(uint8_t pipeRef, const void* buf, uint32_t len, uint32_t timeoutMs) {
    if (!IsOpen() || !impl_->intf || pipeRef == 0) return -1;
    std::lock_guard<std::mutex> lk(impl_->txMutex[pipeRef & 15u]);
    if (!impl_->open || !impl_->intf) return -1;
    kern_return_t kr = (*impl_->intf)->WritePipeTO(impl_->intf, pipeRef, const_cast<void*>(buf), len, timeoutMs, timeoutMs);
    if (kr == KERN_SUCCESS) {
        // Send a Zero-Length Packet (ZLP) when transfer size is an exact multiple of maxPacket
        uint16_t mps = 512;
        for (const auto& p : impl_->pipes) {
            if (p.pipeRef == pipeRef && p.maxPacket > 0) { mps = p.maxPacket; break; }
        }
        if (len > 0 && (len % mps) == 0) {
            uint8_t dummy = 0;
            (*impl_->intf)->WritePipeTO(impl_->intf, pipeRef, &dummy, 0, timeoutMs, timeoutMs);
        }
        return int(len);
    }
    std::fprintf(stderr, "[USB] WritePipeTO(pipe=%u, len=%u) failed kr=0x%08x\n", pipeRef, len, unsigned(kr));
    if (kr == kIOUSBTransactionTimeout) return 0;
    if (kr == kIOUSBPipeStalled) {
        (*impl_->intf)->ClearPipeStallBothEnds(impl_->intf, pipeRef);
        return 0;
    }
    return -1;
}

bool UsbTransport::ClearPipeStall(uint8_t pipeRef) {
    if (!IsOpen() || !impl_->intf || pipeRef == 0) return false;
    return (*impl_->intf)->ClearPipeStallBothEnds(impl_->intf, pipeRef) == KERN_SUCCESS;
}

void UsbTransport::AbortPipe(uint8_t pipeRef) {
    if (!impl_ || !impl_->intf || pipeRef == 0) return;
    (*impl_->intf)->AbortPipe(impl_->intf, pipeRef);
}

} // namespace host::radio
