#pragma once
// Publish a complete file only after the writer and close both succeed.
// A private sibling directory keeps a stale temporary file or symlink out of the write path.
#include "host/posix.h"
#include <filesystem>
#include <fstream>
#include <string>

namespace host {
inline std::filesystem::path Utf8Path(const std::string& name) {
#if defined(_WIN32)
    return std::filesystem::path(std::u8string(name.begin(), name.end()));
#else
    return std::filesystem::path(name);
#endif
}

template<class Write>
bool WriteAtomic(const std::string& path, Write write) {
    std::string dir = path + ".XXXXXX";
    if (!mkdtemp(dir.data())) return false;
    const std::string tmp = dir + "/data";
    std::ofstream out(Utf8Path(tmp), std::ios::binary);
    if (out) write(out);
    out.close();
    const bool ok = out && ReplaceFileAtomic(tmp.c_str(), path.c_str()) == 0;
    std::error_code ec;
    if (!ok) std::filesystem::remove(Utf8Path(tmp), ec);
    std::filesystem::remove(Utf8Path(dir), ec);
    return ok;
}
} // namespace host
