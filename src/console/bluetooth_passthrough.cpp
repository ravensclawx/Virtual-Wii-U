#include "console/bluetooth_passthrough.h"
#include "console/bluetooth.h"
#include "host/posix.h"
#include <libusb.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

namespace console {

namespace {

libusb_context* BtUsbContext() {
    static libusb_context* ctx = [] {
        libusb_context* c = nullptr;
        if (libusb_init(&c) != 0) {
            std::fprintf(stderr, "[BT-USB] libusb_init failed\n");
            return (libusb_context*)nullptr;
        }
        return c;
    }();
    return ctx;
}

uint32_t LocationOf(libusb_device* d) {
    uint8_t ports[8];
    const int n = libusb_get_port_numbers(d, ports, sizeof ports);
    uint32_t loc = uint32_t(libusb_get_bus_number(d)) << 24;
    for (int i = 0; i < n && i < 6; i++) loc |= uint32_t(ports[i] & 0xF) << (20 - 4 * i);
    return loc;
}

bool IsBluetoothHciDevice(libusb_device* dev, const libusb_device_descriptor& dd) {
    // Standard USB Bluetooth Primary Controller: Class 0xE0, SubClass 0x01, Protocol 0x01
    if (dd.bDeviceClass == 0xE0 && dd.bDeviceSubClass == 0x01 && dd.bDeviceProtocol == 0x01)
        return true;
    // Composite devices expose it on an interface descriptor.
    libusb_config_descriptor* cfg = nullptr;
    if (libusb_get_active_config_descriptor(dev, &cfg) != 0 &&
        libusb_get_config_descriptor(dev, 0, &cfg) != 0)
        return false;
    bool found = false;
    for (uint8_t i = 0; i < cfg->bNumInterfaces && !found; ++i) {
        const auto& iface = cfg->interface[i];
        for (int a = 0; a < iface.num_altsetting; ++a) {
            const auto& alt = iface.altsetting[a];
            if (alt.bInterfaceClass == 0xE0 && alt.bInterfaceSubClass == 0x01 && alt.bInterfaceProtocol == 0x01) {
                found = true;
                break;
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    return found;
}

const char* VendorNameFor(uint16_t vid) {
    switch (vid) {
    case 0x0B05: return "ASUS";
    case 0x0A12: return "CSR";
    case 0x0BDA: return "Realtek";
    case 0x0A5C: return "Broadcom";
    case 0x8087: return "Intel";
    case 0x2357: return "TP-Link";
    case 0x057E: return "Nintendo";
    case 0x13D3: return "IMC / Realtek";
    case 0x0CF3: return "Qualcomm Atheros";
    case 0x0E8D: return "MediaTek";
    case 0x33FA: return "Barrot";
    default:     return nullptr;
    }
}

std::string FriendlyName(libusb_device_handle* h, const libusb_device_descriptor& dd) {
    auto readStr = [&](uint8_t idx) -> std::string {
        if (!h || !idx) return {};
        unsigned char buf[256];
        int n = libusb_get_string_descriptor_ascii(h, idx, buf, sizeof buf);
        return n > 0 ? std::string(reinterpret_cast<char*>(buf), size_t(n)) : std::string();
    };
    std::string prod = readStr(dd.iProduct);
    std::string mfg = readStr(dd.iManufacturer);
    const char* vname = VendorNameFor(dd.idVendor);
    char idBuf[24];
    std::snprintf(idBuf, sizeof idBuf, "%04X:%04X", dd.idVendor, dd.idProduct);
    if (!prod.empty() && prod != "Bluetooth Controller" && prod != "Generic Bluetooth Adapter") {
        if (vname && prod.find(vname) == std::string::npos)
            return std::string(vname) + " " + prod + " (" + idBuf + ")";
        return prod + " (" + idBuf + ")";
    }
    if (vname) return std::string(vname) + " USB Bluetooth Adapter (" + idBuf + ")";
    if (!mfg.empty()) return mfg + " Bluetooth (" + idBuf + ")";
    return std::string("USB Bluetooth Adapter (") + idBuf + ")";
}

} // namespace

struct BtPassthrough::Impl {
    BtPassthrough* owner = nullptr;
    libusb_device_handle* handle = nullptr;
    int iface = 0;
    bool detached = false;
    uint8_t epIntrIn = 0x81;
    uint8_t epBulkIn = 0x82;
    uint8_t epBulkOut = 0x02;

    std::atomic<bool> running{false};
    int completed = 0;
    std::thread ioThread;

    libusb_transfer* intrXfer = nullptr;
    libusb_transfer* bulkInXfer = nullptr;
    uint8_t intrBuf[260]{};
    uint8_t bulkInBuf[1024]{};

    std::atomic<int> pendingOut{0};

    static void LIBUSB_CALL OnIntrIn(libusb_transfer* xfer) {
        auto* self = static_cast<Impl*>(xfer->user_data);
        if (!self->running.load(std::memory_order_acquire)) return;
        if (xfer->status == LIBUSB_TRANSFER_COMPLETED && xfer->actual_length > 0) {
            std::vector<uint8_t> pkt(xfer->buffer, xfer->buffer + xfer->actual_length);
            // Filter Read_Local_Supported_Features (0x1003) response: clear Secure Simple Pairing
            // bit (byte 6 bit 3) so IOSU uses legacy PIN pairing required by Wii Remotes.
            if (pkt.size() >= 14 && pkt[0] == 0x0E && pkt[3] == 0x03 && pkt[4] == 0x10 && pkt[5] == 0x00) {
                pkt[12] &= ~0x08u;
            }
            if (self->owner->trace && self->owner->traceN_ < 4000u) {
                self->owner->traceN_++;
                std::printf("[BT-USB] <- event (%zu bytes):", pkt.size());
                for (size_t i = 0; i < pkt.size() && i < 24; ++i) std::printf(" %02x", pkt[i]);
                std::printf("\n");
            }
            self->owner->PushEvent(std::move(pkt));
        } else if (xfer->status != LIBUSB_TRANSFER_CANCELLED && xfer->status != LIBUSB_TRANSFER_TIMED_OUT) {
            if (self->owner->trace)
                std::printf("[BT-USB] intr IN status=%d\n", int(xfer->status));
        }
        if (self->running.load(std::memory_order_acquire)) {
            int r = libusb_submit_transfer(xfer);
            if (r != 0 && r != LIBUSB_ERROR_NO_DEVICE) {
                std::fprintf(stderr, "[BT-USB] resubmit intr IN failed: %s\n", libusb_error_name(r));
            }
        }
    }

    static void LIBUSB_CALL OnBulkIn(libusb_transfer* xfer) {
        auto* self = static_cast<Impl*>(xfer->user_data);
        if (!self->running.load(std::memory_order_acquire)) return;
        if (xfer->status == LIBUSB_TRANSFER_COMPLETED && xfer->actual_length > 0) {
            std::vector<uint8_t> pkt(xfer->buffer, xfer->buffer + xfer->actual_length);
            if (self->owner->trace && self->owner->traceN_ < 4000u) {
                self->owner->traceN_++;
                std::printf("[BT-USB] <- ACL (%zu bytes):", pkt.size());
                for (size_t i = 0; i < pkt.size() && i < 24; ++i) std::printf(" %02x", pkt[i]);
                std::printf("\n");
            }
            self->owner->PushAclIn(std::move(pkt));
        } else if (xfer->status != LIBUSB_TRANSFER_CANCELLED && xfer->status != LIBUSB_TRANSFER_TIMED_OUT) {
            if (self->owner->trace)
                std::printf("[BT-USB] bulk IN status=%d\n", int(xfer->status));
        }
        if (self->running.load(std::memory_order_acquire)) {
            int r = libusb_submit_transfer(xfer);
            if (r != 0 && r != LIBUSB_ERROR_NO_DEVICE) {
                std::fprintf(stderr, "[BT-USB] resubmit bulk IN failed: %s\n", libusb_error_name(r));
            }
        }
    }

    static void LIBUSB_CALL OnOneShotOut(libusb_transfer* xfer) {
        auto* self = static_cast<Impl*>(xfer->user_data);
        if (xfer->status != LIBUSB_TRANSFER_COMPLETED && xfer->status != LIBUSB_TRANSFER_CANCELLED) {
            if (self->owner->trace)
                std::printf("[BT-USB] OUT transfer failed: status=%d\n", int(xfer->status));
        }
        delete[] xfer->buffer;
        libusb_free_transfer(xfer);
        self->pendingOut.fetch_sub(1, std::memory_order_release);
    }

    bool SubmitControlCmd(const uint8_t* data, int len) {
        if (!handle || !running.load(std::memory_order_acquire) || len <= 0) return false;
        auto* buf = new uint8_t[LIBUSB_CONTROL_SETUP_SIZE + len];
        libusb_fill_control_setup(buf,
            uint8_t(LIBUSB_ENDPOINT_OUT) | uint8_t(LIBUSB_REQUEST_TYPE_CLASS) | uint8_t(LIBUSB_RECIPIENT_DEVICE),
            0x00, 0x0000, uint16_t(iface), uint16_t(len));
        std::memcpy(buf + LIBUSB_CONTROL_SETUP_SIZE, data, size_t(len));
        libusb_transfer* xfer = libusb_alloc_transfer(0);
        if (!xfer) { delete[] buf; return false; }
        libusb_fill_control_transfer(xfer, handle, buf, OnOneShotOut, this, 1000);
        pendingOut.fetch_add(1, std::memory_order_relaxed);
        int r = libusb_submit_transfer(xfer);
        if (r != 0) {
            pendingOut.fetch_sub(1, std::memory_order_release);
            delete[] buf;
            libusb_free_transfer(xfer);
            if (owner->trace)
                std::printf("[BT-USB] submit cmd failed: %s\n", libusb_error_name(r));
            return false;
        }
        return true;
    }

    bool SubmitAclOut(const uint8_t* data, int len) {
        if (!handle || !running.load(std::memory_order_acquire) || len <= 0) return false;
        auto* buf = new uint8_t[len];
        std::memcpy(buf, data, size_t(len));
        libusb_transfer* xfer = libusb_alloc_transfer(0);
        if (!xfer) { delete[] buf; return false; }
        libusb_fill_bulk_transfer(xfer, handle, epBulkOut, buf, len, OnOneShotOut, this, 1000);
        pendingOut.fetch_add(1, std::memory_order_relaxed);
        int r = libusb_submit_transfer(xfer);
        if (r != 0) {
            pendingOut.fetch_sub(1, std::memory_order_release);
            delete[] buf;
            libusb_free_transfer(xfer);
            if (owner->trace)
                std::printf("[BT-USB] submit ACL OUT failed: %s\n", libusb_error_name(r));
            return false;
        }
        return true;
    }

    void StartIo() {
        running.store(true, std::memory_order_release);
        completed = 0;

        intrXfer = libusb_alloc_transfer(0);
        libusb_fill_interrupt_transfer(intrXfer, handle, epIntrIn, intrBuf, sizeof(intrBuf), OnIntrIn, this, 0);
        libusb_submit_transfer(intrXfer);

        bulkInXfer = libusb_alloc_transfer(0);
        libusb_fill_bulk_transfer(bulkInXfer, handle, epBulkIn, bulkInBuf, sizeof(bulkInBuf), OnBulkIn, this, 0);
        libusb_submit_transfer(bulkInXfer);

        ioThread = std::thread([this] {
            libusb_context* ctx = BtUsbContext();
            while (running.load(std::memory_order_acquire)) {
                timeval tv{ 0, 50000 }; // 50 ms
                libusb_handle_events_timeout_completed(ctx, &tv, &completed);
            }
            // Drain cancelled transfers briefly.
            for (int i = 0; i < 10 && pendingOut.load(std::memory_order_acquire) > 0; ++i) {
                timeval tv{ 0, 20000 };
                libusb_handle_events_timeout_completed(ctx, &tv, nullptr);
            }
        });
    }

    void StopIo() {
        if (!running.exchange(false, std::memory_order_acq_rel)) return;
        completed = 1;
        if (intrXfer) libusb_cancel_transfer(intrXfer);
        if (bulkInXfer) libusb_cancel_transfer(bulkInXfer);
        if (ioThread.joinable()) ioThread.join();
        // Process final cancellation callbacks before freeing.
        if (libusb_context* ctx = BtUsbContext()) {
            timeval tv{ 0, 50000 };
            libusb_handle_events_timeout_completed(ctx, &tv, nullptr);
        }
        if (intrXfer) { libusb_free_transfer(intrXfer); intrXfer = nullptr; }
        if (bulkInXfer) { libusb_free_transfer(bulkInXfer); bulkInXfer = nullptr; }
    }
};

BtPassthrough::BtPassthrough() : impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
    // Present the Wii U's internal Broadcom Bluetooth module (057e:0305) to OHCI-0:1.
    device_ = { 18, 1, 0x00, 0x02, 0xE0, 0x01, 0x01, 64, 0x7E, 0x05, 0x05, 0x03, 0x00, 0x01, 0, 0, 0, 1 };
    config_ = {
        9, 2, 0, 0, 2, 1, 0, 0xE0, 50,
        9, 4, 0, 0, 3, 0xE0, 0x01, 0x01, 0,
        7, 5, 0x81, 0x03, 16, 0, 1,
        7, 5, 0x82, 0x02, 64, 0, 0,
        7, 5, 0x02, 0x02, 64, 0, 0,
        9, 4, 1, 0, 2, 0xE0, 0x01, 0x01, 0,
        7, 5, 0x83, 0x01, 0, 0, 1,
        7, 5, 0x03, 0x01, 0, 0, 1,
    };
    config_[2] = uint8_t(config_.size());
    config_[3] = uint8_t(config_.size() >> 8);
}

BtPassthrough::~BtPassthrough() {
    Close();
}

std::vector<BtUsbAdapterInfo> BtPassthrough::ListAdapters() {
    std::vector<BtUsbAdapterInfo> out;
    libusb_context* ctx = BtUsbContext();
    if (!ctx) return out;
    libusb_device** list = nullptr;
    const ssize_t n = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < n; ++i) {
        libusb_device_descriptor dd{};
        if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
        if (!IsBluetoothHciDevice(list[i], dd)) continue;
        libusb_device_handle* h = nullptr;
        if (libusb_open(list[i], &h) != 0) continue; // Only list adapters openable via WinUSB / libusb.
        BtUsbAdapterInfo info;
        info.vid = dd.idVendor;
        info.pid = dd.idProduct;
        info.locationId = LocationOf(list[i]);
        info.displayName = FriendlyName(h, dd);
        libusb_close(h);
        out.push_back(std::move(info));
    }
    if (list) libusb_free_device_list(list, 1);
    return out;
}

bool BtPassthrough::Open(uint16_t vid, uint16_t pid, const std::string& memoryFile, std::string& error) {
    Close();
    LoadMemory(memoryFile);

    libusb_context* ctx = BtUsbContext();
    if (!ctx) { error = "libusb could not initialize"; return false; }

    libusb_device** list = nullptr;
    const ssize_t n = libusb_get_device_list(ctx, &list);
    libusb_device* match = nullptr;
    libusb_device_descriptor matchDd{};
    for (ssize_t i = 0; i < n; ++i) {
        libusb_device_descriptor dd{};
        if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
        if (vid && (dd.idVendor != vid || dd.idProduct != pid)) continue;
        if (!vid && !IsBluetoothHciDevice(list[i], dd)) continue;
        libusb_device_handle* probe = nullptr;
        if (libusb_open(list[i], &probe) == 0) {
            libusb_close(probe);
            match = list[i];
            matchDd = dd;
            break;
        }
    }
    if (!match) {
        if (list) libusb_free_device_list(list, 1);
        error = "No openable USB Bluetooth adapter found (bind WinUSB in Settings -> Network)";
        return false;
    }

    int r = libusb_open(match, &impl_->handle);
    if (r != 0) {
        if (list) libusb_free_device_list(list, 1);
        error = std::string("libusb_open failed: ") + libusb_error_name(r);
        return false;
    }

    // Discover Interface 0 Bluetooth HCI endpoints (Interrupt IN, Bulk IN, Bulk OUT).
    impl_->iface = 0;
    impl_->epIntrIn = 0x81;
    impl_->epBulkIn = 0x82;
    impl_->epBulkOut = 0x02;
    libusb_config_descriptor* cfg = nullptr;
    if (libusb_get_active_config_descriptor(match, &cfg) == 0 ||
        libusb_get_config_descriptor(match, 0, &cfg) == 0) {
        for (uint8_t i = 0; i < cfg->bNumInterfaces; ++i) {
            const auto& alt = cfg->interface[i].altsetting[0];
            if (alt.bInterfaceClass == 0xE0 && alt.bInterfaceSubClass == 0x01 && alt.bInterfaceProtocol == 0x01) {
                impl_->iface = alt.bInterfaceNumber;
                for (uint8_t e = 0; e < alt.bNumEndpoints; ++e) {
                    const auto& ep = alt.endpoint[e];
                    const uint8_t type = ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK;
                    const bool isIn = (ep.bEndpointAddress & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_IN;
                    if (type == LIBUSB_TRANSFER_TYPE_INTERRUPT && isIn) impl_->epIntrIn = ep.bEndpointAddress;
                    else if (type == LIBUSB_TRANSFER_TYPE_BULK && isIn) impl_->epBulkIn = ep.bEndpointAddress;
                    else if (type == LIBUSB_TRANSFER_TYPE_BULK && !isIn) impl_->epBulkOut = ep.bEndpointAddress;
                }
                break;
            }
        }
        libusb_free_config_descriptor(cfg);
    }
    if (list) libusb_free_device_list(list, 1);

    if (libusb_kernel_driver_active(impl_->handle, impl_->iface) == 1) {
        if (libusb_detach_kernel_driver(impl_->handle, impl_->iface) == 0)
            impl_->detached = true;
    }
    r = libusb_claim_interface(impl_->handle, impl_->iface);
    if (r != 0) {
        error = std::string("libusb_claim_interface failed: ") + libusb_error_name(r);
        Close();
        return false;
    }

    const std::string name = FriendlyName(impl_->handle, matchDd);
    std::printf("[BT-USB] Opened %s (iface=%d, intr=0x%02X, bulkIn=0x%02X, bulkOut=0x%02X)\n",
                name.c_str(), impl_->iface, impl_->epIntrIn, impl_->epBulkIn, impl_->epBulkOut);

    impl_->StartIo();
    return true;
}

void BtPassthrough::Close() {
    if (!impl_) return;
    impl_->StopIo();
    if (impl_->handle) {
        libusb_release_interface(impl_->handle, impl_->iface);
        if (impl_->detached) {
            libusb_attach_kernel_driver(impl_->handle, impl_->iface);
            impl_->detached = false;
        }
        libusb_close(impl_->handle);
        impl_->handle = nullptr;
    }
    std::lock_guard<std::mutex> g(queueMutex_);
    events_.clear();
    aclIn_.clear();
}

bool BtPassthrough::IsOpen() const {
    return impl_ && impl_->handle != nullptr && impl_->running.load(std::memory_order_acquire);
}

void BtPassthrough::LoadMemory(const std::string& file) {
    memoryFile_ = file;
    stored_.clear();
    if (file.empty()) return;
    if (FILE* f = std::fopen(file.c_str(), "rb")) {
        StoredKey s;
        while (stored_.size() < 16 &&
               std::fread(s.address.data(), 1, 6, f) == 6 &&
               std::fread(s.key.data(), 1, 16, f) == 16) {
            stored_.push_back(s);
        }
        std::fclose(f);
    }
}

void BtPassthrough::SaveMemory() const {
    if (memoryFile_.empty()) return;
    const std::string tmp = memoryFile_ + ".tmp";
    if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
        for (const StoredKey& s : stored_) {
            std::fwrite(s.address.data(), 1, 6, f);
            std::fwrite(s.key.data(), 1, 16, f);
        }
        std::fclose(f);
        host::ReplaceFileAtomic(tmp.c_str(), memoryFile_.c_str());
    }
}

void BtPassthrough::PushEvent(std::vector<uint8_t> evt) {
    std::lock_guard<std::mutex> g(queueMutex_);
    if (events_.size() < 256) events_.push_back(std::move(evt));
}

void BtPassthrough::PushAclIn(std::vector<uint8_t> pkt) {
    std::lock_guard<std::mutex> g(queueMutex_);
    if (aclIn_.size() < 512) aclIn_.push_back(std::move(pkt));
}

void BtPassthrough::Complete(uint16_t opcode, const std::vector<uint8_t>& ret) {
    std::vector<uint8_t> e = { 0x0E, uint8_t(3 + ret.size()), 1, uint8_t(opcode), uint8_t(opcode >> 8) };
    e.insert(e.end(), ret.begin(), ret.end());
    PushEvent(std::move(e));
}

void BtPassthrough::OnBusReset() {
    std::lock_guard<std::mutex> g(queueMutex_);
    events_.clear();
    aclIn_.clear();
}

void BtPassthrough::PressSync() {
    std::printf("[BT-USB] Console SYNC pressed (injecting FF 01 08)\n");
    PushEvent({ 0xFF, 1, 0x08 });
}

void BtPassthrough::HoldSync() {
    std::printf("[BT-USB] Console SYNC held (injecting FF 01 09)\n");
    PushEvent({ 0xFF, 1, 0x09 });
}

void BtPassthrough::Millisecond() {
    if (SyncHolds().load(std::memory_order_relaxed) > 0) {
        SyncHolds().fetch_sub(1);
        HoldSync();
    }
}

bool BtPassthrough::HandleLocalCommand(const uint8_t* p, int len) {
    if (len < 3) return true;
    const uint16_t opcode = uint16_t(p[0] | (p[1] << 8));
    const uint8_t plen = uint8_t(std::min<int>(p[2], len - 3));
    const uint8_t* arg = p + 3;

    // 1. Broadcom / Wii U vendor-specific commands (OGF 0x3F: 0xFC00..0xFFFF).
    // Non-Broadcom USB dongles reject these; answer with the exact BCM20702A1 responses IOSU expects.
    if ((opcode >> 10) == 0x3Fu) {
        if (opcode == 0xFC79) {
            if (plen) Complete(opcode, { 0x12 });
            else Complete(opcode, { 0x00, 0x3F, 0, 0, 0, 0, 0 });
        } else {
            Complete(opcode, { 0x00 });
        }
        return true;
    }

    // 1b. HCI_Read_Local_Version_Information (0x1001): report the Wii U's internal Broadcom
    // BCM20702A1 build 517 (0x4205) so IOSU does not think the Bluetooth firmware is mismatched
    // and trigger a console system update prompt.
    if (opcode == 0x1001) {
        Complete(opcode, { 0x00, 0x03, 0x05, 0x42, 0x03, 0x0F, 0x00, 0x0C, 0x21 });
        return true;
    }

    // 2. Stored Link Keys (0x0C0D Read, 0x0C11 Write, 0x0C12 Delete).
    // Modern BT 4.x/5.x USB dongles omit NVRAM link-key storage; persist them locally so paired
    // real Wii Remotes stay paired across restarts.
    if (opcode == 0x0C0D) {
        for (const StoredKey& s : stored_) {
            std::vector<uint8_t> e = { 0x15, 23, 1 };
            e.insert(e.end(), s.address.begin(), s.address.end());
            e.insert(e.end(), s.key.begin(), s.key.end());
            PushEvent(std::move(e));
        }
        Complete(opcode, { 0x00, 16, 0, uint8_t(stored_.size()), 0 });
        return true;
    }
    if (opcode == 0x0C11) {
        uint8_t count = 0;
        for (int i = 0; i < arg[0] && 1 + (i + 1) * 22 <= plen; ++i) {
            StoredKey s;
            std::memcpy(s.address.data(), arg + 1 + i * 22, 6);
            std::memcpy(s.key.data(), arg + 7 + i * 22, 16);
            bool put = false;
            for (StoredKey& o : stored_) {
                if (o.address == s.address) { o = s; put = true; }
            }
            if (!put && stored_.size() < 16) { stored_.push_back(s); put = true; }
            if (put) count++;
        }
        SaveMemory();
        Complete(opcode, { 0x00, count });
        return true;
    }
    if (opcode == 0x0C12) {
        uint16_t count = 0;
        const bool deleteAll = plen >= 7 && arg[6] != 0;
        for (size_t i = 0; i < stored_.size(); ) {
            if (deleteAll || (plen >= 6 && std::memcmp(stored_[i].address.data(), arg, 6) == 0)) {
                stored_.erase(stored_.begin() + long(i));
                count++;
            } else {
                ++i;
            }
        }
        SaveMemory();
        Complete(opcode, { 0x00, uint8_t(count), uint8_t(count >> 8) });
        return true;
    }

    return false;
}

int BtPassthrough::ClassRequest(const uint8_t setup[8], std::vector<uint8_t>& data) {
    if ((setup[0] & 0x60) == 0x20 && !(setup[0] & 0x80)) {
        if (trace && traceN_ < 4000u && data.size() >= 3) {
            traceN_++;
            const uint16_t op = uint16_t(data[0] | (data[1] << 8));
            std::printf("[BT-USB] -> cmd %04x (%zu bytes):", op, data.size());
            for (size_t i = 0; i < data.size() && i < 24; ++i) std::printf(" %02x", data[i]);
            std::printf("\n");
        }
        if (!HandleLocalCommand(data.data(), int(data.size()))) {
            impl_->SubmitControlCmd(data.data(), int(data.size()));
        }
        return 0;
    }
    return kStall;
}

int BtPassthrough::In(int ep, uint8_t* buf, int maxLen) {
    std::lock_guard<std::mutex> g(queueMutex_);
    std::deque<std::vector<uint8_t>>* q = ep == 0x81 ? &events_ : ep == 0x82 ? &aclIn_ : nullptr;
    if (!q || q->empty()) return kNak;
    std::vector<uint8_t>& e = q->front();
    const int n = int(e.size()) < maxLen ? int(e.size()) : maxLen;
    std::memcpy(buf, e.data(), size_t(n));
    if (size_t(n) < e.size()) e.erase(e.begin(), e.begin() + n);
    else q->pop_front();
    return n;
}

int BtPassthrough::Out(int ep, const uint8_t* buf, int len) {
    if (ep != 0x02 || len < 4) return len;
    if (trace && traceN_ < 4000u) {
        traceN_++;
        std::printf("[BT-USB] -> ACL (%d bytes):", len);
        for (int i = 0; i < len && i < 24; ++i) std::printf(" %02x", buf[i]);
        std::printf("\n");
    }
    impl_->SubmitAclOut(buf, len);
    return len;
}

} // namespace console
