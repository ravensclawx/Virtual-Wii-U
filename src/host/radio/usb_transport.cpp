// The USB host transport for the userspace Wi-Fi driver: libusb, synchronous transfers.
// Linux: the adapter's kernel driver (rtw88_8822bu) is detached from the interface while it is open here and
// given back on Close; the user needs write access to the device node (a udev rule). Windows: the adapter must
// be bound to WinUSB (GamePadAdapter.exe) for libusb to open it.
//
// The location id is made the way macOS made its (the program began there): the bus number in the top byte, then one nibble per port on
// the path from the root (so a saved UsbWifiLocation keeps meaning one socket on this host).
#include "host/radio/usb_transport.h"
#include <libusb.h>
#include <cstdio>
#include <mutex>

namespace host::radio {

namespace {

libusb_context* Context() {
    static libusb_context* ctx = [] {
        libusb_context* c = nullptr;
        if (libusb_init(&c) != 0) { std::fprintf(stderr, "[USB] libusb could not start\n"); return (libusb_context*)nullptr; }
        return c;
    }();
    return ctx;
}

UsbSpeed MapSpeed(int s) {
    switch (s) {
        case LIBUSB_SPEED_LOW:  return UsbSpeed::Low;
        case LIBUSB_SPEED_FULL: return UsbSpeed::Full;
        case LIBUSB_SPEED_HIGH: return UsbSpeed::High;
        case LIBUSB_SPEED_SUPER: case LIBUSB_SPEED_SUPER_PLUS: return UsbSpeed::Super;
        default: return UsbSpeed::Unknown;
    }
}

uint32_t LocationOf(libusb_device* d) {
    uint8_t ports[8];
    const int n = libusb_get_port_numbers(d, ports, sizeof ports);
    uint32_t loc = uint32_t(libusb_get_bus_number(d)) << 24;
    for (int i = 0; i < n && i < 6; i++) loc |= uint32_t(ports[i] & 0xF) << (20 - 4 * i);
    return loc;
}

std::string StringOf(libusb_device_handle* h, uint8_t index) {
    if (!h || !index) return {};
    unsigned char buf[256];
    const int n = libusb_get_string_descriptor_ascii(h, index, buf, sizeof buf);
    return n > 0 ? std::string(reinterpret_cast<char*>(buf), size_t(n)) : std::string();
}

} // namespace

std::vector<UsbDeviceInfo> EnumerateUsbDevices() {
    std::vector<UsbDeviceInfo> out;
    libusb_context* ctx = Context();
    if (!ctx) return out;
    libusb_device** list = nullptr;
    const ssize_t n = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < n; i++) {
        libusb_device_descriptor dd{};
        if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
        UsbDeviceInfo info;
        info.vid = dd.idVendor;
        info.pid = dd.idProduct;
        info.locationId = LocationOf(list[i]);
        info.speed = MapSpeed(libusb_get_device_speed(list[i]));
        // Names need the device opened; a device this user may not open is listed without them.
        libusb_device_handle* h = nullptr;
        if (libusb_open(list[i], &h) == 0) {
            info.product = StringOf(h, dd.iProduct);
            info.vendor = StringOf(h, dd.iManufacturer);
            libusb_close(h);
        }
        out.push_back(std::move(info));
    }
    if (list) libusb_free_device_list(list, 1);
    return out;
}

struct UsbTransport::Impl {
    libusb_device_handle* handle = nullptr;
    int iface = 0;
    bool detached = false;
    bool open = false;
    UsbSpeed speed = UsbSpeed::Unknown;
    std::vector<UsbPipeInfo> pipes;
    std::mutex ctrlMutex;
    std::mutex txMutex[16];

    const UsbPipeInfo* Pipe(uint8_t ref) const {
        for (const auto& p : pipes) if (p.pipeRef == ref) return &p;
        return nullptr;
    }
};

UsbTransport::UsbTransport() : impl_(std::make_unique<Impl>()) {}
UsbTransport::~UsbTransport() { Close(); }

bool UsbTransport::Open(uint16_t vid, uint16_t pid, uint32_t locationId, std::string& error) {
    Close();
    libusb_context* ctx = Context();
    if (!ctx) { error = "libusb is not available"; return false; }
    libusb_device** list = nullptr;
    const ssize_t n = libusb_get_device_list(ctx, &list);
    libusb_device* found = nullptr;
    for (ssize_t i = 0; i < n && !found; i++) {
        libusb_device_descriptor dd{};
        if (libusb_get_device_descriptor(list[i], &dd) != 0 || dd.idVendor != vid || dd.idProduct != pid) continue;
        if (locationId == 0 || LocationOf(list[i]) == locationId) found = libusb_ref_device(list[i]);
    }
    if (list) libusb_free_device_list(list, 1);
    if (!found) { error = "USB Wi-Fi adapter not found"; return false; }

    libusb_device_handle* h = nullptr;
    const int rc = libusb_open(found, &h);
    impl_->speed = MapSpeed(libusb_get_device_speed(found));
    if (rc != 0) {
        libusb_unref_device(found);
        error = std::string("Could not open the USB Wi-Fi adapter: ") + libusb_strerror(rc) +
                (rc == LIBUSB_ERROR_ACCESS ? " (no permission for the device: a udev rule is needed)" : "");
        return false;
    }

    // Configuration 1 if the device has none (some hubs leave vendor devices unconfigured).
    int cfg = 0;
    if (libusb_get_configuration(h, &cfg) == 0 && cfg == 0) {
        libusb_config_descriptor* cd = nullptr;
        if (libusb_get_config_descriptor(found, 0, &cd) == 0) {
            libusb_set_configuration(h, cd->bConfigurationValue);
            libusb_free_config_descriptor(cd);
        }
    }

    libusb_config_descriptor* cd = nullptr;
    if (libusb_get_active_config_descriptor(found, &cd) != 0 || !cd || cd->bNumInterfaces == 0) {
        if (cd) libusb_free_config_descriptor(cd);
        libusb_close(h); libusb_unref_device(found);
        error = "USB Wi-Fi adapter exposes no interface";
        return false;
    }
    const libusb_interface_descriptor& id = cd->interface[0].altsetting[0];
    impl_->iface = id.bInterfaceNumber;
    impl_->detached = false;
    if (libusb_kernel_driver_active(h, impl_->iface) == 1) {
        if (libusb_detach_kernel_driver(h, impl_->iface) == 0) impl_->detached = true;
    }
    if (const int c = libusb_claim_interface(h, impl_->iface); c != 0) {
        libusb_free_config_descriptor(cd);
        if (impl_->detached) libusb_attach_kernel_driver(h, impl_->iface);
        libusb_close(h); libusb_unref_device(found);
        error = std::string("Could not claim USB Wi-Fi interface: ") + libusb_strerror(c);
        return false;
    }
    impl_->pipes.clear();
    for (uint8_t e = 0; e < id.bNumEndpoints; e++) {
        const libusb_endpoint_descriptor& ep = id.endpoint[e];
        UsbPipeInfo pi;
        pi.pipeRef = uint8_t(e + 1);   // endpoints in descriptor order, from 1
        pi.epAddr = ep.bEndpointAddress;
        pi.isIn = (ep.bEndpointAddress & 0x80) != 0;
        pi.xferType = ep.bmAttributes & 3;
        pi.maxPacket = ep.wMaxPacketSize & 0x7FF;
        pi.interval = ep.bInterval;
        impl_->pipes.push_back(pi);
    }
    libusb_free_config_descriptor(cd);
    libusb_unref_device(found);
    impl_->handle = h;
    impl_->open = true;
    return true;
}

void UsbTransport::Close() {
    if (!impl_ || !impl_->handle) return;
    impl_->open = false;
    std::lock_guard<std::mutex> lk(impl_->ctrlMutex);
    libusb_release_interface(impl_->handle, impl_->iface);
    if (impl_->detached) libusb_attach_kernel_driver(impl_->handle, impl_->iface);
    libusb_close(impl_->handle);
    impl_->handle = nullptr;
    impl_->detached = false;
    impl_->pipes.clear();
}

bool UsbTransport::IsOpen() const { return impl_ && impl_->open; }
UsbSpeed UsbTransport::Speed() const { return impl_ ? impl_->speed : UsbSpeed::Unknown; }
const std::vector<UsbPipeInfo>& UsbTransport::Pipes() const { return impl_->pipes; }

uint8_t UsbTransport::FindBulkPipe(bool isIn, uint8_t epNum) const {
    for (const auto& p : impl_->pipes) {
        if (p.xferType != LIBUSB_TRANSFER_TYPE_BULK || p.isIn != isIn) continue;
        if (epNum == 0 || (p.epAddr & 0x0Fu) == (epNum & 0x0Fu)) return p.pipeRef;
    }
    return 0;
}

bool UsbTransport::ControlRead(uint8_t reqType, uint8_t req, uint16_t value, uint16_t index,
                               void* out, uint16_t len, uint32_t timeoutMs) {
    if (!IsOpen()) return false;
    std::lock_guard<std::mutex> lk(impl_->ctrlMutex);
    if (!impl_->open) return false;
    return libusb_control_transfer(impl_->handle, reqType, req, value, index, static_cast<unsigned char*>(out), len, timeoutMs) >= 0;
}

bool UsbTransport::ControlWrite(uint8_t reqType, uint8_t req, uint16_t value, uint16_t index,
                                const void* in, uint16_t len, uint32_t timeoutMs) {
    if (!IsOpen()) return false;
    std::lock_guard<std::mutex> lk(impl_->ctrlMutex);
    if (!impl_->open) return false;
    return libusb_control_transfer(impl_->handle, reqType, req, value, index,
                                   static_cast<unsigned char*>(const_cast<void*>(in)), len, timeoutMs) >= 0;
}

int UsbTransport::BulkRead(uint8_t pipeRef, void* buf, uint32_t len, uint32_t timeoutMs) {
    if (!IsOpen() || pipeRef == 0) return -1;
    const UsbPipeInfo* p = impl_->Pipe(pipeRef);
    if (!p) return -1;
    int got = 0;
    const int rc = libusb_bulk_transfer(impl_->handle, p->epAddr, static_cast<unsigned char*>(buf), int(len), &got, timeoutMs);
    if (rc == 0) return got;
    if (rc == LIBUSB_ERROR_TIMEOUT) return got;   // what arrived before the time ran out (0 if nothing)
    if (rc == LIBUSB_ERROR_PIPE) { libusb_clear_halt(impl_->handle, p->epAddr); return 0; }
    return -1;
}

int UsbTransport::BulkWrite(uint8_t pipeRef, const void* buf, uint32_t len, uint32_t timeoutMs) {
    if (!IsOpen() || pipeRef == 0) return -1;
    const UsbPipeInfo* p = impl_->Pipe(pipeRef);
    if (!p) return -1;
    std::lock_guard<std::mutex> lk(impl_->txMutex[pipeRef & 15u]);
    if (!impl_->open) return -1;
    int sent = 0;
    const int rc = libusb_bulk_transfer(impl_->handle, p->epAddr, static_cast<unsigned char*>(const_cast<void*>(buf)), int(len), &sent, timeoutMs);
    if (rc == 0) {
        // A zero-length packet when the transfer is a whole number of packets.
        const uint16_t mps = p->maxPacket ? p->maxPacket : 512;
        if (len > 0 && (len % mps) == 0) {
            int z = 0;
            libusb_bulk_transfer(impl_->handle, p->epAddr, nullptr, 0, &z, timeoutMs);
        }
        return int(len);
    }
    std::fprintf(stderr, "[USB] bulk write (pipe=%u, len=%u) failed: %s\n", pipeRef, len, libusb_strerror(rc));
    if (rc == LIBUSB_ERROR_TIMEOUT) return 0;
    if (rc == LIBUSB_ERROR_PIPE) { libusb_clear_halt(impl_->handle, p->epAddr); return 0; }
    return -1;
}

bool UsbTransport::ClearPipeStall(uint8_t pipeRef) {
    if (!IsOpen() || pipeRef == 0) return false;
    const UsbPipeInfo* p = impl_->Pipe(pipeRef);
    return p && libusb_clear_halt(impl_->handle, p->epAddr) == 0;
}

// libusb's synchronous transfers cannot be cancelled from another thread; a waiting transfer ends at its time
// limit (100 ms by default), which is what the callers of AbortPipe wait for anyway.
void UsbTransport::AbortPipe(uint8_t) {}

} // namespace host::radio
