#pragma once
// A Wii Remote: a device of its own on the Bluetooth radio (console/bluetooth.h), which the console's own
// Bluetooth stack finds, pairs with and reads.
//
// STAND-IN: a Wii Remote runs its own firmware, which is not among the dumps. This is its behaviour on the air
// from the L2CAP level up, written from what is publicly known of it and from what IOSU's stack asks:
//   - SYNC (the red button under the battery cover): for 20 s it answers a limited inquiry and a page, and
//     takes the console's address as the PIN. It keeps the console's address and the link key.
//   - Any button while it is off and paired: it pages the console and opens the two HID channels itself
//     (control, 0x11, then interrupt, 0x13), as IOSU's stack requires of a known device.
//   - A service record (asked for once, after pairing) and the HID reports: buttons, acceleration, the
//     camera's two points of the Sensor Bar, status, and its memory (calibration data).
// ASSUMPTIONS: the service record and the report descriptor in it are rebuilt, not copied from a real one;
// the address is made up; the camera's settings are stored and not used. The acceleration sensor and a Nunchuk
// are modelled as numbers given from the host's side (their calibration blocks are typical public values, not
// read from a real one); there is no Motion Plus (the console checks a Motion Plus is genuine, and nothing here
// can answer that). Full IR reports approximate spot size and intensity.
#include <atomic>
#include <string>
#include "console/bluetooth.h"

namespace remote {

// What the person holding it does; set from the host's side at any time.
enum class Extension { None, Nunchuk, Classic, ClassicPro };
struct Hands {
    std::atomic<uint32_t> buttons{0};      // kLeft .. kHome
    std::atomic<int> pointX{-1}, pointY{-1}; // where on the screen it points, in thousandths; -1: away from it
    std::atomic<bool> wiiTv{false}; // host pointer calibration for the Wii video output
    std::atomic<bool> atGamePad{false};    // the screen it points at is the GamePad's, not the television's
    // The world around it: the GamePad's Sensor Bar lights are lit (set by the program from the GamePad).
    std::atomic<bool> gamePadLights{false};
    std::atomic<int> sync{0};              // presses of its SYNC button not yet taken
    std::atomic<int> calling{0};           // ms for which it still calls its console (kept across the console's restarts)
    // The Pro Controller's: its buttons (kPro...) and two sticks, in thousandths of full travel.
    std::atomic<uint32_t> pro{0};
    std::atomic<int> lx{0}, ly{0}, rx{0}, ry{0};
    // The Wii Remote's acceleration (with gravity) in its own axes, in thousandths of g: lying face up it is
    // (0, 0, 1000). Which way X and Y point is taken from public descriptions (X towards its left side, Y
    // towards its back end, away from the pointer), an ASSUMPTION that only the host's mapping depends on.
    std::atomic<int> ax{0}, ay{0}, az{1000};
    // A Nunchuk in its extension port: its stick (thousandths, up positive), its acceleration as above in its own
    // axes, and its C and Z buttons (kC, kZ among `buttons`).
    std::atomic<Extension> extension{Extension::None};
    std::atomic<int> lt{0}, rt{0}; // Classic Controller trigger travel, 0..1000
    std::atomic<int> nx{0}, ny{0}, nax{0}, nay{0}, naz{1000};
};
enum class Kind { Remote, Pro };
Hands& TheHands(Kind kind = Kind::Remote);
// What the person sees and feels of it; read from the host's side at any time. The four player lamps (bit 0 the
// first) and the rumble motor are as the console's output reports last set them: the lamps with report 0x11,
// the motor with bit 0 of the first byte of every output report. Its loudspeaker is in remote/speaker.h.
struct Feedback {
    std::atomic<bool> pairing{false};      // answering a limited inquiry after SYNC
    std::atomic<bool> linked{false};       // it has a link with the console
    std::atomic<bool> rumble{false};
    std::atomic<uint8_t> leds{0};
};
Feedback& TheFeedback(Kind kind = Kind::Remote);
enum : uint32_t {
    kLeft = 0x0001, kRight = 0x0002, kDown = 0x0004, kUp = 0x0008, kPlus = 0x0010,
    kTwo = 0x0100, kOne = 0x0200, kB = 0x0400, kA = 0x0800, kMinus = 0x1000, kHome = 0x8000,
    kC = 0x10000, kZ = 0x20000,            // the Nunchuk's
};
// The Pro Controller's buttons, as the bits of its three report bytes (which are sent inverted).
enum : uint32_t {
    kProR = 0x000002, kProPlus = 0x000004, kProHome = 0x000008, kProMinus = 0x000010, kProL = 0x000020, kProDown = 0x000040, kProRight = 0x000080,
    kProZL = 0x000100, kProB = 0x000200, kProY = 0x000400, kProA = 0x000800, kProX = 0x001000, kProZR = 0x002000, kProUp = 0x004000, kProLeft = 0x008000,
    kProR3 = 0x010000, kProL3 = 0x020000,
};
uint32_t ProButtonNamed(const std::string& name);
uint32_t ButtonNamed(const std::string& name);
// The console is off: is a controller that it is paired with (its files and the module's are in `dir`) having a
// button pressed? Such a controller calls the module, which wakes the console; it goes on calling for a while.
bool CallsSleepingConsole(const std::string& dir);   // "a", "b", "1", "2", "plus", "minus", "home", "up", ...; 0 if none

class WiiRemote : public console::BtPeer {
public:
    explicit WiiRemote(Kind kind = Kind::Remote);
    void LoadMemory(const std::string& file);
    // The tables of the extension cipher (tools/extension_cipher.py). Without them a Pro Controller stays off.
    void LoadCipher(const std::string& file);

    console::BtAddress Address() const override { return { uint8_t(pro_ ? 0x22 : 0x21), 0x43, 0x65, 0x17, 0x1E, 0x00 }; }
    const char* DeviceName() const override { return pro_ ? "Nintendo RVL-CNT-01-UC" : "Nintendo RVL-CNT-01"; }
    std::array<uint8_t, 3> ClassOfDevice() const override { return { uint8_t(pro_ ? 0x08 : 0x04), 0x25, 0x00 }; } // peripheral: gamepad, joystick
    std::array<uint8_t, 8> Features() const override { return { 0xBC, 0x02, 0x04, 0x38, 0x08, 0x00, 0x00, 0x00 }; }
    bool Discoverable() const override { return syncMs_ > 0 && Usable(); }
    bool Pageable() const override { return syncMs_ > 0 && Usable(); }
    bool Usable() const { return !pro_ || !cipher_.empty(); }
    bool AcceptPin(const console::BtAddress& host, const uint8_t* pin, int len) override;
    void StoreKey(const console::BtAddress& host, const console::BtKey& key) override;
    bool KeyFor(const console::BtAddress& host, console::BtKey& key) const override;
    void LinkUp(console::BtRadio& radio, const console::BtAddress& host, bool pagedByDevice) override;
    void LinkDown() override;
    void RadioRestarted();
    void FromHost(const std::vector<uint8_t>& frame) override;
    void Millisecond(console::BtRadio& radio) override;

private:
    struct Channel { uint16_t psm = 0, mine = 0, theirs = 0; bool open = false, in = false, out = false; };
    console::BtRadio* radio_ = nullptr;     // while linked
    bool byDevice_ = false;
    Channel channels_[4];
    uint8_t nextId_ = 1;
    uint32_t syncMs_ = 0, reportMs_ = 0;
    uint32_t recentLinkMs_ = 0, retryMs_ = 0;
    // What the remote keeps: the console it belongs to, and its memory chip.
    bool paired_ = false;
    console::BtAddress host_{};
    console::BtKey key_{};
    std::vector<uint8_t> memory_;
    uint8_t camera_[0x34] = {};
    const bool pro_;                        // a Wii U Pro Controller: see the .cpp
    const char* const tag_;
    uint8_t extension_[0x100] = {};         // the Pro Controller's built-in "extension" registers
    int sentX_ = -1, sentY_ = -1;
    uint32_t sentSticks_ = 0;
    Extension port_ = Extension::None;
    bool Classic() const { return port_ == Extension::Classic || port_ == Extension::ClassicPro; }
    void SampleClassic();
    bool paused_ = false;                   // an extension came or went: no data reports until the console sets a mode
    void Plug(Extension device);
    uint32_t Moved() const;
    Hands& hands_;
    Feedback& feedback_;
    std::vector<uint8_t> cipher_;           // the cipher's tables: 7 rows of 6, then 9 tables of 256
    bool ciphered_ = false;                 // the console has switched the cipher on and given a key
    uint8_t ft_[8] = {}, sb_[8] = {};       // the two key streams made from it
    void MakeKey();
    void Encrypt(uint8_t* data, size_t n, uint32_t address) const;
    std::string file_;
    // HID
    bool secondHalf_ = false;
    uint8_t mode_ = 0x30, leds_ = 0;
    bool continuous_ = false, cameraOn_ = false, changed_ = true;
    uint32_t sentButtons_ = 0;

    void Save() const;
    Channel* ByMine(uint16_t cid);
    Channel* ByPsm(uint16_t psm);
    void Send(uint16_t cid, const std::vector<uint8_t>& payload);
    void Signal(uint8_t code, uint8_t id, const std::vector<uint8_t>& body);
    void Signalling(const uint8_t* p, size_t n);
    void Connect(uint16_t psm);
    void Configured(Channel& c);
    void Services(Channel& c, const uint8_t* p, size_t n);
    void Output(const uint8_t* p, size_t n);
    void Input(const std::vector<uint8_t>& report);
    void Buttons(std::vector<uint8_t>& report) const;
    void DataReport();
};

} // namespace remote
