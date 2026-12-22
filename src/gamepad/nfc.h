#pragma once
// The NFC reader chip (the firmware names a BCM20791 patch file) on the SPI bus. A stand-in at the chip's SPI
// side: it answers the firmware's messages and can present one tag from a file; no radio is modelled.
//
// From the firmware's transport (Userial, LVC 0x52c20-0x52dd0) and from watching it run:
//   chip select  GPIO 0xF0005104
//   interrupt    GPIO 0xF000510C, an input the firmware polls: low makes it read
//   write        01 00 <length, 2 bytes, high first> <message>
//   read         the firmware sends 02 00, then reads a 2-byte length (high first; 0 = nothing), then that
//                many bytes in the same transfer
//   a message    starts with a type byte: 0x10 in front of an NCI packet, 0x01 in front of a vendor command in
//                HCI form (answered as type 0x04, "command complete"); 0xf0 messages are not answered
// What the firmware does with these answers (run with Splatoon, which starts the reader at launch): reset,
// the "wake" poke, its patch written in 0xfc4c blocks and started with 0xfc4e, reset, init, a vendor
// request (group 15, operation 4), the discovery map and four configuration writes; it then reports
// "NFC State Change : 02, 01" and the title goes on. Before this the firmware showed error 165-6596.
// When a title wants a tag the firmware starts discovery (group 1, operation 3) for NFC-A, B, F and 15693.
// A tag (Type 2, NTAG215 layout) can be put on the reader from a dump file: control command "amiibo FILE",
// "amiibo off" to take it away. Checked with the console's
// amiibo Settings and two made-up tags: the firmware activates the tag, reads its version, signature and
// capability page, rejects an ordinary empty tag ("CC mismatch"), and for one with an amiibo's capability
// bytes sends the password, reads all pages in three blocks and reports the tag; the console's software then
// read it and said "This amiibo is not supported." (the content was empty). A real dump completed owner registration and wrote a
// separate sidecar in amiibo Settings.
// ASSUMPTIONS: every field of the chip's answers (the init answer's contents, "status 0" for whatever is not
// listed, the activation notification, credits, the status byte after tag data); they are what an NCI
// controller would send, and the firmware accepted each one used so far. pad.nfc prints every message.
#include "gamepad/services.h"
#include "soc/spi_device.h"
#include <cstdint>
#include <memory>
#include <string>

namespace gamepad {

struct TagImage {
    uint8_t pages[540]{};
    std::string overlay;
    static std::shared_ptr<TagImage> Load(const char* path, std::string& error);
};

class Nfc final : public soc::SpiDevice {
public:
    explicit Nfc(Services& soc);
    ~Nfc() override;

    // The SPI side.
    void Select(bool active) override;
    void Send(uint8_t byte) override;
    uint8_t Receive() override;
    // The chip's interrupt line: low while it has something to be read.
    bool InterruptLow() const;

    // Puts a tag on the reader from a dump file (or "blank", "test"); null takes it away. Writes go to
    // "<file>.written", which is read in place of the file when it exists: the dump itself is never changed.
    void Tag(std::shared_ptr<TagImage> image);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
