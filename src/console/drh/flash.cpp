// See flash.h.
#include "console/drh/flash.h"
#include "host/posix.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

namespace console {

// ---------------------------------------------------------------------------------------------------------
// The file behind the chip (the host's side: nothing here is seen by the firmware)
// ---------------------------------------------------------------------------------------------------------
void DrhFlash::Blank() { std::fill(data.begin(), data.end(), 0xFF); }

void DrhFlash::Open(const std::string& file) {
    const char* fp = file.c_str();
    path = file;
    std::ifstream in(fp, std::ios::binary);
    std::vector<uint8_t> saved((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (saved.size() == data.size()) { data = saved; std::printf("[DRH] flash: contents from %s\n", fp); }
}

void DrhFlash::Save() {
    if (!dirty || path.empty()) return;
    const std::string tmp = path + ".tmp";
    if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
        const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
        std::fclose(f);
        if (ok && host::ReplaceFileAtomic(tmp.c_str(), path.c_str()) == 0) dirty = false;
    }
}

} // namespace console
