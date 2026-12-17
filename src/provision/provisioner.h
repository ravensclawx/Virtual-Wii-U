// Orchestrates provisioning a complete offline Wii U + GamePad data folder directly from
// Nintendo's public NUS server using user-supplied keys.
#pragma once
#include <atomic>
#include <functional>
#include <string>
#include "provision/keys.h"

namespace provision {

struct Progress {
    double fraction = 0.0;        // 0.0 .. 1.0
    std::string stage;            // short headline
    std::string detail;           // current file / title
};

using ProgressCallback = std::function<void(const Progress&)>;

struct ProvisionOptions {
    std::string outputRoot;                // data folder that will receive <systemSubdir>/console and /gamepad
    std::string systemSubdir = "system";   // "system" normally, or "system.staging" when rebuilding while running
    Region region = Region::USA;
    std::string versionId = "latest";      // "latest" or any release id from AvailableFirmwareVersions() (e.g. "5.5.6", "3.1.0", "1.0.x")
    SystemKeys keys;
    std::string otpPath;                   // optional 1024-byte console otp.bin for online/NNID identity
    std::string seepromPath;               // optional 512-byte console seeprom.bin for online/NNID identity
};

// Downloads system titles from Nintendo NUS, synthesizes OTP/SEEPROM, builds SLC/SLCCMPT/MLC and
// GamePad flash/EEPROM images. Safe to run on a worker thread.
bool ProvisionFromNus(const ProvisionOptions& opts, std::string& error,
                      const std::atomic<bool>* cancel = nullptr,
                      const ProgressCallback& onProgress = {});

} // namespace provision
