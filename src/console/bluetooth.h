#pragma once
// The console's Bluetooth module: a USB device that speaks the standard host-controller interface (HCI).
//
// STAND-IN: the module's own firmware is not among the dumps. It is modelled by what it says on its USB side,
// as the console's Bluetooth stack (IOSU, Broadcom's stack under Nintendo's "WUD" layer) uses it, read from that
// code: the start-up commands and what is taken from their answers, the link keys the module keeps for the
// console (the console's own file has only addresses and names: a paired controller whose key the module does
// not return at start is forgotten), inquiry with signal strength, names, connections in both directions,
// the PIN and link-key exchange, sniff mode, and ACL data with its flow control.
// Behind it is a radio with no physics: devices (BtPeer) are in range or not. What happens between the module
// and a device on the air (paging, the link manager's exchange, the key arithmetic) is not modelled: a pairing
// makes a random key that both sides keep, and a link is authenticated when both hold the same key.
// ASSUMPTIONS: the module's address and version numbers are made up; the vendor commands of the start-up
// (FC6E, FC1D, FC79) get the shortest answers the stack accepts.
#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <string>
#include "console/usb_device.h"

namespace console {

using BtAddress = std::array<uint8_t, 6>;   // as on the wire, lowest byte first
using BtKey = std::array<uint8_t, 16>;

class BtPeer;

// Long presses of the console's SYNC button not yet taken (set from the host's side).
std::atomic<int>& SyncHolds();

// What a device on the air can ask of the module's radio.
class BtRadio {
public:
    virtual ~BtRadio() = default;
    // Page the console. False if it is not listening (or the device is already linked); try again later.
    virtual bool Page(BtPeer& peer) = 0;
    // One L2CAP frame (length, channel, payload) to the console.
    virtual void ToHost(BtPeer& peer, const std::vector<uint8_t>& frame) = 0;
    // The device ends the link.
    virtual void Drop(BtPeer& peer) = 0;
};

// A device on the air.
class BtPeer {
public:
    virtual ~BtPeer() = default;
    virtual BtAddress Address() const = 0;
    virtual const char* DeviceName() const = 0;
    virtual std::array<uint8_t, 3> ClassOfDevice() const = 0;
    virtual std::array<uint8_t, 8> Features() const = 0;
    virtual bool Discoverable() const = 0;                 // answers a limited inquiry
    virtual bool Pageable() const = 0;                     // answers a page and a name request
    virtual bool AcceptPin(const BtAddress& host, const uint8_t* pin, int len) = 0;
    virtual void StoreKey(const BtAddress& host, const BtKey& key) = 0;
    virtual bool KeyFor(const BtAddress& host, BtKey& key) const = 0;
    virtual void LinkUp(BtRadio& radio, const BtAddress& host, bool pagedByDevice) = 0;
    virtual void LinkDown() = 0;
    virtual void FromHost(const std::vector<uint8_t>& frame) = 0;
    virtual void Millisecond(BtRadio& radio) = 0;
};

class BtModule : public UsbDevice, public BtRadio {
public:
    BtModule();
    const char* Name() const override { return "BT"; }
    bool HighSpeed() const override { return false; }
    const std::vector<uint8_t>& DeviceDescriptor() const override { return device_; }
    const std::vector<uint8_t>& ConfigDescriptor() const override { return config_; }
    int ClassRequest(const uint8_t setup[8], std::vector<uint8_t>& data) override;
    int In(int ep, uint8_t* buf, int maxLen) override;
    int Out(int ep, const uint8_t* buf, int len) override;
    void OnBusReset() override { Reset(); }
    // One millisecond of the module's and its radio's own time (not the USB bus's: the bus may be off).
    void Millisecond();
    // The console's red SYNC button is wired to this module, which reports it as a vendor event
    // (FF, one byte, 08: IOSU 0x11f3de9c, "BT: SYNC Button Pressed").
    void PressSync() { events_.push_back({ 0xFF, 1, 0x08 }); }
    // SYNC held for ten seconds: the module's event that makes IOSU forget every paired controller (FF, one
    // byte, 09: IOSU 0x11f3de9c -> 0x11f3cd8c). That the event stands for the long press is taken from the Wii.
    void HoldSync() { events_.push_back({ 0xFF, 1, 0x09 }); }

    // The link keys the module keeps, in a file. Devices in range.
    void LoadMemory(const std::string& file);
    void Add(BtPeer* peer) { peers_.push_back(peer); }
    // The console's "Bluetooth mode" pin (Latte's pin 27). IOSU drives it low and resets the module before
    // every power-down and in its background mode: the module then works by itself, and a device it holds a key
    // for that calls it makes it raise its request line to the power controller (`wake`).
    // ASSUMPTION: that this is what the mode is, from IOSU's side of it alone (it sets nothing else up, and
    // answers the power controller's "BT interrupt request").
    void SetStandalone(bool on) { if (on && !standalone_) Reset(); if (!on) asked_ = false; standalone_ = on; }
    std::function<void()> wake;

    bool Page(BtPeer& peer) override;
    void ToHost(BtPeer& peer, const std::vector<uint8_t>& frame) override;
    void Drop(BtPeer& peer) override;

private:
    struct Link {
        BtPeer* peer = nullptr;
        uint16_t handle = 0;
        bool up = false, asked = false;    // asked: a connection request is with the host
        std::vector<uint8_t> fromHost;     // an L2CAP frame being put together
    };
    struct Stored { BtAddress address; BtKey key; };
    std::vector<uint8_t> device_, config_;
    std::deque<std::vector<uint8_t>> events_;   // HCI events waiting to be read
    std::deque<std::vector<uint8_t>> aclIn_;    // ACL packets waiting to be read
    std::vector<BtPeer*> peers_;
    std::vector<Link> links_;
    std::vector<Stored> stored_;
    std::string memoryFile_;
    BtAddress address_ = { 0x12, 0x34, 0x56, 0x7B, 0x2A, 0x18 };
    uint32_t inquiryMs_ = 0, inquiryAt_ = 0;    // time left in an inquiry, and when its results are reported
    uint8_t inquiryMode_ = 0;
    uint8_t name_[248] = {};
    uint8_t classOfDevice_[3] = { 0, 0, 0 };
    uint8_t scanEnable_ = 0;
    bool standalone_ = false, asked_ = false;
    uint32_t traceN_ = 0;
    uint64_t random_ = 0x2545F4914F6CDD1Dull;
    void Reset();
    void Command(const uint8_t* p, int len);
    void Complete(uint16_t opcode, const std::vector<uint8_t>& ret);
    void Status(uint16_t opcode, uint8_t status);
    void Event(uint8_t code, std::vector<uint8_t> body);
    void SaveMemory() const;
    BtPeer* PeerAt(const uint8_t* address) const;
    Link* LinkOf(const BtPeer* peer);
    Link* LinkAt(const uint8_t* address);
    Link* LinkBy(uint16_t handle);
    void Up(Link& link, bool pagedByDevice);
    void Down(Link& link, uint8_t reason);
};

} // namespace console
