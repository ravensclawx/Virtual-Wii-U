// See flash.h.
#include "gamepad/flash.h"
#include "host/posix.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gamepad {

static bool ReadFile(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END); const long n = std::ftell(f); std::fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? size_t(n) : 0);
    const bool ok = n > 0 && std::fread(out.data(), 1, size_t(n), f) == size_t(n);
    std::fclose(f);
    return ok;
}

bool FlashImage::Load(const std::string& dir, std::string& error) {
    overlay_ = dir + "/flash.bin.overlay";
    // what the firmware wrote in an earlier run, in place of the dump
    if (FILE* o = std::fopen(overlay_.c_str(), "rb")) {
        std::fclose(o);
        if (ReadFile(overlay_, data)) return true;
        error = overlay_ + " cannot be read"; return false;
    }
    if (ReadFile(dir + "/flash.bin", data)) return true;
    error = dir + "/flash.bin is missing or cannot be read";
    return false;
}

void FlashImage::Save() {
    if (!dirty) return;
    const std::string tmp = overlay_ + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    dirty = false;                               // (cleared first: the GamePad's thread may write on)
    if (f && std::fwrite(data.data(), 1, data.size(), f) == data.size() && std::fclose(f) == 0) {
        if (host::ReplaceFileAtomic(tmp.c_str(), overlay_.c_str()) != 0) {
            dirty = true;
            std::fprintf(stderr, "[gamepad] could not replace %s\n", overlay_.c_str());
        }
    }
    else { if (f) std::fclose(f); dirty = true; std::fprintf(stderr, "[gamepad] could not write %s\n", overlay_.c_str()); }
}

} // namespace gamepad
