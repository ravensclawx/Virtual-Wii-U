#pragma once
// The GamePad host chip (soc.h) running Nintendo's own firmware, seen as a device on the console's USB port.
// Nothing here answers the console: every reply comes from the firmware through the chip model's USB
// controller. This class only carries packets between the two and keeps the chip's clock moving.
//
// The chip is a computer of its own, and it runs on a host thread of its own: the console's hardware model says
// how much of the chip's time has passed (Advance) and the thread runs the chip that far, a quarter of a
// millisecond at a time. Everything that reaches into the chip from the console's side (the USB bus, the audio
// and video inputs) takes the chip between two such steps; the audio and video inputs arrive at the exact moment
// of the chip's time at which the console gave them. The chip may be up to kMostBehind of its own time
// behind the console; beyond that the console's side waits for it.
#include "console/usb_device.h"
#include "host/platform.h"
#include "host/precise_sleep.h"
#include "console/drh/soc.h"
#include "console/drh/usb_function.h"
#include "console/drh/video.h"
#include "host/radio/usb_air_bridge.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <pthread.h>

namespace console {

class DrhDevice : public UsbDevice {
public:
    ~DrhDevice() override {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
    }
    bool Load(const std::string& path, const std::string& flashPath, std::string* err) {
        if (!soc_.LoadFirmware(path, flashPath, err)) return false;
        soc_.Usb().SetBusPower(true);    // the port is powered whenever the console is on
        thread_ = std::thread([this] { Loop(); });
        return true;
    }
    const char* Name() const override { return "DRH"; }
    bool OwnsControlPipe() const override { return true; }
    const std::vector<uint8_t>& DeviceDescriptor() const override { return none_; }
    const std::vector<uint8_t>& ConfigDescriptor() const override { return none_; }

    // Advances the chip. `ltTicks` are periods of the console's 1.8984375 MHz timer; the chip's clock is 108 MHz,
    // 512/9 times that. Returns +1 when the firmware has switched its pull-up on, -1 when off, 0 for no change.
    int Advance(uint32_t ltTicks) {
        frac_ += uint64_t(ltTicks) * 512u;
        const uint64_t n = frac_ / 9u;
        frac_ -= n * 9u;
        given_ += n;
        owed_.fetch_add(n, std::memory_order_release);
        while (owed_.load(std::memory_order_relaxed) > kMostBehind && !stop_.load(std::memory_order_relaxed)) host::CpuRelax();
        const bool up = pullUp_.load(std::memory_order_relaxed);
        if (up == up_) return 0;
        up_ = up;
        return up ? 1 : -1;
    }
    // The chip's inputs from the console: its GamePad sound (see DrhSoc::AudioIn) and GamePad picture
    // (DrhSoc::VideoFrame), and whether its encoder is running and wants pictures.
    // Each arrives at the chip at the moment of the chip's own time at which the console gave it, however far
    // the chip's thread is behind just then: the firmware stamps pictures and sound with its clock, and the
    // GamePad's firmware checks those stamps to a millisecond.
    void AudioIn(const uint8_t* be16, int frames) {
        Input in; in.at = given_; in.frames = frames; in.data.assign(be16, be16 + size_t(frames) * 4);
        std::lock_guard<std::mutex> lk(q_); inputs_.push_back(std::move(in)); queued_.fetch_add(1, std::memory_order_release);
    }
    void VideoFrame(const uint8_t* rgbx, int stride) {
        Input in; in.at = given_; in.picture = true; in.stride = stride;
        if (rgbx) in.data.assign(rgbx, rgbx + size_t(stride) * 480);
        std::lock_guard<std::mutex> lk(q_); inputs_.push_back(std::move(in)); queued_.fetch_add(1, std::memory_order_release);
    }
    bool Encoding() { return encoding_.load(std::memory_order_acquire); }
    uint64_t GivenUs() const { return given_ / 108u; }

    void OnBusReset() override { Hold g(*this); soc_.Usb().BusReset(); newAddress_ = -1; for (auto& a : in_) a.clear(); std::fill(std::begin(outPos_), std::end(outPos_), 0u); SyncUsbFlags(); }
    void OnSuspend(bool suspended) override { Hold g(*this); soc_.Usb().Suspend(suspended); }
    int RawSetup(const uint8_t s[8]) override {
        Hold g(*this);
        in_[0].clear(); outPos_[0] = 0;
        newAddress_ = (s[0] == 0x00 && s[1] == 0x05) ? (s[2] & 0x7F) : -1;   // the bus address changes after the status stage
        soc_.Usb().Setup(s);
        SyncUsbFlags();
        return 8;
    }
    int RawControlIn(uint8_t* buf, int maxLen) override {
        if (in_[0].empty() && !(inActiveMask_.load(std::memory_order_acquire) & 1u)) return kNak;
        Hold g(*this);
        const int n = Collect(0, buf, maxLen);
        if (n >= 0 && newAddress_ >= 0) { address = uint8_t(newAddress_); newAddress_ = -1; }
        SyncUsbFlags();
        return n;
    }
    int RawControlOut(const uint8_t* buf, int len) override { Hold g(*this); int r = Deliver(0, buf, len); SyncUsbFlags(); return r; }
    int In(int ep, uint8_t* buf, int maxLen) override {
        const int idx = ep & 15;
        if (idx >= DrhUsbf::kEps) return kStall;
        if (in_[idx].empty() && !(inActiveMask_.load(std::memory_order_acquire) & (1u << idx))) return kNak;
        Hold g(*this);
        int r = Collect(idx, buf, maxLen);
        SyncUsbFlags();
        return r;
    }
    int Out(int ep, const uint8_t* buf, int len) override { Hold g(*this); int r = Deliver(ep & 15, buf, len); SyncUsbFlags(); return r; }
    int IsoIn(int ep, uint8_t* buf, int maxLen) override {
        const int idx = ep & 15;
        if (idx >= DrhUsbf::kEps) return 0;
        if (!(inActiveMask_.load(std::memory_order_acquire) & (1u << idx))) return 0;
        Hold g(*this);
        const int r = soc_.Usb().In(idx, buf, maxLen);
        SyncUsbFlags();
        return r < 0 ? 0 : r;
    }

private:
    static constexpr uint64_t kStep = 27000;          // periods of the chip's 108 MHz clock: a quarter of a millisecond
    static constexpr uint64_t kMostBehind = 540000;   // 5 ms
    // The least the thread runs the chip at once while the console keeps giving it time: each round of the console's
    // loop gives it only a few dozen periods, and a step of that size was mostly taking and giving back the locks.
    // (A step is shorter when an input falls due sooner, or when no more time has come for a while.)
    static constexpr uint64_t kLeastStep = 3375;      // 31.25 microseconds
    // Takes the chip between two steps of its thread. The thread lets a waiting caller go first.
    struct Hold {
        DrhDevice& d;
        explicit Hold(DrhDevice& dev) : d(dev) { d.waiting_.fetch_add(1); d.m_.lock(); d.waiting_.fetch_sub(1); }
        ~Hold() { d.m_.unlock(); }
    };
    void Loop() {
        host::SetThreadName("GamePad host chip");
        host::SetThreadInteractive();
        uint32_t idle = 0;
        while (!stop_.load(std::memory_order_relaxed)) {
            const uint64_t owed = owed_.load(std::memory_order_acquire);
            uint64_t untilInput = ~0ull;
            while (queued_.load(std::memory_order_acquire)) {   // the console's inputs whose moment has come
                Input in;
                {
                    std::lock_guard<std::mutex> lk(q_);
                    if (inputs_.empty()) break;
                    if (inputs_.front().at > done_) { untilInput = inputs_.front().at - done_; break; }
                    in = std::move(inputs_.front()); inputs_.pop_front(); queued_.fetch_sub(1, std::memory_order_relaxed);
                }
                std::lock_guard<std::mutex> lk(m_);
                if (in.picture) soc_.VideoFrame(in.data.empty() ? nullptr : in.data.data(), in.stride);
                else soc_.AudioIn(in.data.data(), in.frames);
            }
            // Too little time to be worth a step: wait for more, briefly spinning, then sleeping (the console's side
            // gives a quarter of a step every few microseconds, and the chip may be 5 ms behind). A short step is
            // still made after a while, for when the console's time stands still.
            if (!owed || (owed < kLeastStep && untilInput > owed && idle < 64u)) {
                if (++idle < 16u) host::CpuRelax();
                else host::PreciseSleep(std::chrono::microseconds(owed ? 30 : 100));
                continue;
            }
            idle = 0;
            const uint64_t n = std::min({owed, kStep, untilInput});
            while (waiting_.load(std::memory_order_relaxed)) host::CpuRelax();
            {
                std::lock_guard<std::mutex> lk(m_);
                soc_.Run(n);
                pullUp_.store(soc_.Usb().PullUp(), std::memory_order_relaxed);
                SyncUsbFlags();
            }
            done_ += n;
            owed_.fetch_sub(n, std::memory_order_release);
        }
    }

    struct Input { uint64_t at = 0; bool picture = false; int frames = 0, stride = 0; std::vector<uint8_t> data; };
    std::deque<Input> inputs_;   // under q_
    std::atomic<uint32_t> queued_{0}; // inputs_.size(), read without q_
    std::mutex q_;
    uint64_t given_ = 0;         // the chip's time the console has reached (the console's thread)
    uint64_t done_ = 0;          // the chip's time the chip has reached (its own thread)
    DrhSoc soc_;
    std::mutex m_;
    std::atomic<int> waiting_{0};
    void SyncUsbFlags() {
        inActiveMask_.store(soc_.Usb().InActiveMask(), std::memory_order_release);
        encoding_.store(soc_.Video().Encoding(), std::memory_order_release);
    }

    std::atomic<uint64_t> owed_{0};
    std::atomic<uint32_t> inActiveMask_{0};
    std::atomic<bool> pullUp_{false}, encoding_{false}, stop_{false};
    std::thread thread_;
    std::vector<uint8_t> none_;
    std::vector<uint8_t> in_[DrhUsbf::kEps];
    uint32_t outPos_[DrhUsbf::kEps] = {};
    uint64_t frac_ = 0;
    bool up_ = false;
    int newAddress_ = -1;

    int PacketSize(int n) { const uint32_t s = n ? (soc_.Usb().ep[n].r[1] & 0x7FFu) : 64u; return s ? int(s) : 64; }
    // The host controller model moves whole transfers; the chip moves packets. A transfer ends when it is full
    // or a short packet arrives; until then what has arrived is kept and the controller is told to try again.
    int Collect(int n, uint8_t* buf, int maxLen) {
        if (n >= DrhUsbf::kEps) return kStall;
        DrhUsbf& u = soc_.Usb();
        const int size = PacketSize(n);
        uint8_t pkt[1024];
        if (maxLen == 0) { const int r = u.In(n, pkt, 0); return r < 0 ? r : 0; }
        auto& a = in_[n];
        while (int(a.size()) < maxLen) {
            const int r = u.In(n, pkt, std::min(size, maxLen - int(a.size())));
            if (r == DrhUsbf::kStall) { a.clear(); return kStall; }
            if (r < 0) return kNak;
            a.insert(a.end(), pkt, pkt + r);
            if (r < size) break;
        }
        const int got = int(a.size());
        if (got) std::memcpy(buf, a.data(), size_t(got));
        a.clear();
        return got;
    }
    int Deliver(int n, const uint8_t* buf, int len) {
        if (n >= DrhUsbf::kEps) return kStall;
        DrhUsbf& u = soc_.Usb();
        const int size = PacketSize(n);
        uint32_t& pos = outPos_[n];
        do {
            const int r = u.Out(n, buf + pos, std::min(size, len - int(pos)));
            if (r == DrhUsbf::kStall) { pos = 0; return kStall; }
            if (r < 0) return kNak;
            pos += uint32_t(r);
        } while (int(pos) < len);
        pos = 0;
        return len;
    }
};

} // namespace console
