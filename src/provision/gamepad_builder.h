// Builds a 32 MiB GamePad SPI flash image (flash.bin) and 2 KiB UIC EEPROM (uic_eeprom.bin)
// from the NUS DRC firmware title (00050010-10043X00) and language data title (00050010-10044X00).
#pragma once
#include <string>
#include "provision/keys.h"
#include "provision/nus.h"

namespace provision {

bool BuildGamepadFiles(const std::string& gamepadDir, Region region,
                       const DownloadedTitle& drcFwTitle, const DownloadedTitle* drcLangTitle,
                       std::string& error);

} // namespace provision
