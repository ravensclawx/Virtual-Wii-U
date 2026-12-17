#pragma once
// A device on an emulated USB port. The host controller delivers transactions; the base class runs the
// control pipe (endpoint 0) and the standard requests from descriptors the subclass supplies.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace console {

class UsbDevice {
public:
    enum : int { kNak = -1, kStall = -2 };
    virtual ~UsbDevice() = default;
    virtual const char* Name() const = 0;
    virtual bool HighSpeed() const { return true; }

    // Descriptors (little-endian, as on the wire).
    virtual const std::vector<uint8_t>& DeviceDescriptor() const = 0;
    virtual const std::vector<uint8_t>& ConfigDescriptor() const = 0;
    virtual std::vector<uint8_t> StringDescriptor(uint8_t index) const { (void)index; return {}; }
    // Requests the base class does not answer (class and vendor requests, class descriptors).
    // IN: fill `data` (at most wLength) and return the length. OUT: `data` holds the payload; return 0.
    virtual int ClassRequest(const uint8_t setup[8], std::vector<uint8_t>& data) { (void)setup; (void)data; return kStall; }
    // Data endpoints. In: number of bytes produced, kNak when there is nothing to send, kStall.
    virtual int In(int ep, uint8_t* buf, int maxLen) { (void)ep; (void)buf; (void)maxLen; return kNak; }
    virtual int Out(int ep, const uint8_t* buf, int len) { (void)ep; (void)buf; return len; }
    // An isochronous endpoint asked once in a (micro)frame: one packet, or 0 bytes when the device has none.
    virtual int IsoIn(int ep, uint8_t* buf, int maxLen) { const int r = In(ep, buf, maxLen); return r < 0 ? 0 : r; }
    virtual void OnConfigured(uint8_t config) { (void)config; }
    virtual void OnSetInterface(uint8_t iface, uint8_t alt) { (void)iface; (void)alt; }
    virtual void OnBusReset() {}
    // One frame of the bus (1 ms) has passed. Only the full-speed controllers give this.
    virtual void Frame() {}
    // The bus has been idle for 3 ms (no start-of-frame packets reach the device), or has become active again.
    virtual void OnSuspend(bool suspended) {}
    // A device that runs its own control pipe (one driven by real firmware) says so and gets every control
    // transaction as it is, with nothing answered here.
    virtual bool OwnsControlPipe() const { return false; }
    virtual int RawSetup(const uint8_t setup[8]) { (void)setup; return kStall; }
    virtual int RawControlIn(uint8_t* buf, int maxLen) { (void)buf; (void)maxLen; return kStall; }
    virtual int RawControlOut(const uint8_t* buf, int len) { (void)buf; (void)len; return kStall; }

    // ---- used by the host controller ----
    uint8_t address = 0;
    uint8_t configuration = 0;
    bool trace = false;
    void BusReset() { address = 0; configuration = 0; pendingAddress_ = -1; ctrl_.clear(); ctrlPos_ = 0; OnBusReset(); }
    int Setup(const uint8_t setup[8]) {
        if (OwnsControlPipe()) {
            if (trace) std::printf("[USB] %s: setup %02x %02x value %04x index %04x length %u\n", Name(), setup[0], setup[1], setup[2] | (setup[3] << 8), setup[4] | (setup[5] << 8), setup[6] | (setup[7] << 8));
            return RawSetup(setup);
        }
        std::memcpy(setup_, setup, 8);
        ctrl_.clear(); ctrlPos_ = 0; stalled_ = false;
        const uint16_t wLength = uint16_t(setup[6] | (setup[7] << 8));
        if (setup[0] & 0x80) { // device to host: the answer is prepared now
            const int n = Request(ctrl_);
            if (n < 0) stalled_ = true;
            else if (ctrl_.size() > wLength) ctrl_.resize(wLength);
        } else ctrl_.reserve(wLength);
        if (trace) std::printf("[USB] %s: setup %02x %02x value %04x index %04x length %u%s\n", Name(), setup[0], setup[1],
                               setup[2] | (setup[3] << 8), setup[4] | (setup[5] << 8), wLength, stalled_ ? "  -> STALL" : "");
        return 8;
    }
    int ControlIn(uint8_t* buf, int maxLen) {
        if (OwnsControlPipe()) return RawControlIn(buf, maxLen);
        if (stalled_) return kStall;
        if (!(setup_[0] & 0x80)) { // status stage of a host-to-device request: carry it out now
            const int n = Request(ctrl_);
            if (n < 0) return kStall;
            if (pendingAddress_ >= 0) { address = uint8_t(pendingAddress_); pendingAddress_ = -1; }
            return 0;
        }
        const int n = int(ctrl_.size() - ctrlPos_) < maxLen ? int(ctrl_.size() - ctrlPos_) : maxLen;
        if (n > 0) std::memcpy(buf, ctrl_.data() + ctrlPos_, size_t(n));
        ctrlPos_ += size_t(n);
        return n;
    }
    int ControlOut(const uint8_t* buf, int len) {
        if (OwnsControlPipe()) return RawControlOut(buf, len);
        if (stalled_) return kStall;
        if (!(setup_[0] & 0x80)) ctrl_.insert(ctrl_.end(), buf, buf + len); // data stage; (IN requests: status stage)
        return len;
    }

private:
    uint8_t setup_[8] = {};
    std::vector<uint8_t> ctrl_;
    size_t ctrlPos_ = 0;
    bool stalled_ = false;
    int pendingAddress_ = -1;

    int Request(std::vector<uint8_t>& data) {
        const uint8_t type = setup_[0], req = setup_[1];
        const uint16_t value = uint16_t(setup_[2] | (setup_[3] << 8));
        if ((type & 0x60) == 0) { // standard
            switch (req) {
            case 0x00: data.assign({ 0, 0 }); return 2;                    // GET_STATUS
            case 0x01: case 0x03: return 0;                                 // CLEAR/SET_FEATURE
            case 0x05: pendingAddress_ = value & 0x7F; return 0;            // SET_ADDRESS (takes effect after status)
            case 0x06: {                                                    // GET_DESCRIPTOR
                const uint8_t kind = uint8_t(value >> 8), index = uint8_t(value);
                if ((type & 0x1F) == 0) {
                    if (kind == 1) { data = DeviceDescriptor(); return int(data.size()); }
                    if (kind == 2) { data = ConfigDescriptor(); return int(data.size()); }
                    if (kind == 3) {
                        if (index == 0) { data.assign({ 4, 3, 0x09, 0x04 }); return 4; }
                        data = StringDescriptor(index);
                        return data.empty() ? int(kStall) : int(data.size());
                    }
                    if (kind == 6 || kind == 7) return kStall;              // no other-speed configuration
                }
                return ClassRequest(setup_, data);
            }
            case 0x08: data.assign({ configuration }); return 1;            // GET_CONFIGURATION
            case 0x09: configuration = uint8_t(value); OnConfigured(configuration); return 0; // SET_CONFIGURATION
            case 0x0A: data.assign({ 0 }); return 1;                        // GET_INTERFACE
            case 0x0B: OnSetInterface(setup_[4], uint8_t(value)); return 0; // SET_INTERFACE
            default: break;
            }
        }
        return ClassRequest(setup_, data);
    }
};

} // namespace console
