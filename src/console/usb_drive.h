#pragma once
// A USB hard drive in one of the console's external ports: a high-speed mass-storage device (bulk-only
// transport, SCSI transparent command set) whose sectors are an image file on the host.
//
// STAND-IN (PHILOSOPHY.md rule 6): no particular drive is modelled. This is a generic drive seen only at its
// USB side: its descriptors, the bulk-only transport's command and status wrappers (USB Mass Storage Class
// Bulk-Only Transport 1.0) and the SCSI commands a host's driver sends a disk (SPC-4 / SBC-3). Behind that
// there is no bridge chip and no disk mechanism: every command is done at once and the medium never fails.
// ASSUMPTIONS: the identity (vendor and product numbers, names, serial number) is made up; the drive calls
// itself a fixed disk with 512-byte sectors and a write cache; it is always spun up and ready; it knows no
// ATA pass-through, so a host that asks the disk behind the bridge for its own identity or power state is
// told the command is not supported.
#include <string>
#include <vector>
#include "console/usb_device.h"
#include "host/storage/disk_image.h"

namespace console {

class UsbDrive final : public UsbDevice {
public:
    UsbDrive();
    // The image file to use from now on. False (and nothing changes hands) if it cannot be opened.
    bool Open(const std::string& imageFile);
    void Close();
    bool HasImage() const { return disk_.IsOpen(); }
    uint64_t Sectors() const { return disk_.Sectors(); }

    const char* Name() const override { return "USB drive"; }
    const std::vector<uint8_t>& DeviceDescriptor() const override { return device_; }
    const std::vector<uint8_t>& ConfigDescriptor() const override { return config_; }
    std::vector<uint8_t> StringDescriptor(uint8_t index) const override;
    int ClassRequest(const uint8_t setup[8], std::vector<uint8_t>& data) override;
    int In(int ep, uint8_t* buf, int maxLen) override;
    int Out(int ep, const uint8_t* buf, int len) override;
    void OnBusReset() override { ResetTransport(); }

    // One SCSI command, as the transport hands it over. `out` is what the host sent with it. Returns the
    // status (0 good, 1 failed: the reason is kept for REQUEST SENSE) and fills `in` with what the drive sends.
    int Scsi(const uint8_t* cdb, int cdbLen, const std::vector<uint8_t>& out, std::vector<uint8_t>& in);

    bool traceCommands = false;

private:
    enum class Phase { Command, DataOut, DataIn, Status, Broken };
    void ResetTransport();
    void TakeCommand(const uint8_t* cbw, int len);
    void Finish(int status, uint32_t done);
    int Fail(uint8_t key, uint8_t asc, uint8_t ascq = 0) { sense_[0] = key; sense_[1] = asc; sense_[2] = ascq; return 1; }

    std::vector<uint8_t> device_, config_;
    host::DiskImage disk_;
    Phase phase_ = Phase::Command;
    uint8_t cdb_[16] = {};
    int cdbLen_ = 0;
    uint32_t tag_ = 0, hostLength_ = 0, sent_ = 0, residue_ = 0;
    bool lastShort_ = false;
    uint8_t status_ = 0;
    std::vector<uint8_t> dataIn_, dataOut_;
    uint8_t sense_[3] = {};          // key, additional code, qualifier of the last failed command
    bool seen_[256] = {};            // commands already named in the log
};

} // namespace console
