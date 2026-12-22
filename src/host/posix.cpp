// host::MakeSparse and host::ReplaceFile (posix.h), and on Windows the POSIX calls MinGW's runtime lacks.
#include "host/posix.h"
#include <cerrno>
#include <cstdio>

#if defined(_WIN32)
#include <windows.h>
#include <winioctl.h>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>

namespace {

// Files are opened in binary mode unless the program asks otherwise (MinGW's default is text).
const int g_binaryMode = (_set_fmode(_O_BINARY), 0);

HANDLE Handle(int fd) { return reinterpret_cast<HANDLE>(_get_osfhandle(fd)); }

std::wstring Wide(const char* utf8) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    std::wstring w(size_t(n > 0 ? n - 1 : 0), L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w.data(), n);
    return w;
}

void SetErrnoFromWin32(DWORD e) {
    switch (e) {
        case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: errno = ENOENT; break;
        case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: errno = EACCES; break;
        case ERROR_ALREADY_EXISTS: case ERROR_FILE_EXISTS: errno = EEXIST; break;
        case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: errno = ENOSPC; break;
        case ERROR_INVALID_HANDLE: errno = EBADF; break;
        default: errno = EIO; break;
    }
}

// The file mapping objects behind the views mmap made, closed by munmap.
std::mutex g_mapMu;
std::unordered_map<void*, HANDLE> g_maps;

} // namespace

extern "C" {

ssize_t pread(int fd, void* buf, size_t count, off_t offset) {
    (void)g_binaryMode;
    HANDLE h = Handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED ov{};
    ov.Offset = DWORD(uint64_t(offset));
    ov.OffsetHigh = DWORD(uint64_t(offset) >> 32);
    DWORD got = 0;
    const DWORD want = count > 0x40000000u ? 0x40000000u : DWORD(count);
    if (!ReadFile(h, buf, want, &got, &ov)) {
        const DWORD e = GetLastError();
        if (e == ERROR_HANDLE_EOF) return 0;
        SetErrnoFromWin32(e);
        return -1;
    }
    return ssize_t(got);
}

ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset) {
    HANDLE h = Handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED ov{};
    ov.Offset = DWORD(uint64_t(offset));
    ov.OffsetHigh = DWORD(uint64_t(offset) >> 32);
    DWORD put = 0;
    const DWORD want = count > 0x40000000u ? 0x40000000u : DWORD(count);
    if (!WriteFile(h, buf, want, &put, &ov)) { SetErrnoFromWin32(GetLastError()); return -1; }
    return ssize_t(put);
}

int fsync(int fd) {
    HANDLE h = Handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (!FlushFileBuffers(h)) {
        const DWORD e = GetLastError();
        if (e == ERROR_ACCESS_DENIED) return 0;   // a read-only handle: nothing to flush
        SetErrnoFromWin32(e);
        return -1;
    }
    return 0;
}

void* mmap(void* addr, size_t length, int prot, int flags, int fd, off_t offset) {
    (void)addr; (void)flags;
    if (prot != PROT_READ || length == 0) { errno = EINVAL; return MAP_FAILED; }
    HANDLE h = Handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return MAP_FAILED; }
    HANDLE m = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!m) { SetErrnoFromWin32(GetLastError()); return MAP_FAILED; }
    void* view = MapViewOfFile(m, FILE_MAP_READ, DWORD(uint64_t(offset) >> 32), DWORD(uint64_t(offset)), length);
    if (!view) { SetErrnoFromWin32(GetLastError()); CloseHandle(m); return MAP_FAILED; }
    std::lock_guard<std::mutex> lk(g_mapMu);
    g_maps[view] = m;
    return view;
}

int munmap(void* addr, size_t) {
    if (!UnmapViewOfFile(addr)) { errno = EINVAL; return -1; }
    std::lock_guard<std::mutex> lk(g_mapMu);
    if (auto it = g_maps.find(addr); it != g_maps.end()) { CloseHandle(it->second); g_maps.erase(it); }
    return 0;
}

char* mkdtemp(char* tmpl) {
    const size_t n = std::strlen(tmpl);
    if (n < 6 || std::strcmp(tmpl + n - 6, "XXXXXX") != 0) { errno = EINVAL; return nullptr; }
    static const char kChars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int attempt = 0; attempt < 100; attempt++) {
        for (size_t i = n - 6; i < n; i++) {
            static std::random_device rd;
            tmpl[i] = kChars[rd() % (sizeof kChars - 1)];
        }
        if (CreateDirectoryW(Wide(tmpl).c_str(), nullptr)) return tmpl;
        if (GetLastError() != ERROR_ALREADY_EXISTS) { SetErrnoFromWin32(GetLastError()); return nullptr; }
    }
    errno = EEXIST;
    return nullptr;
}

int flock(int fd, int op) {
    HANDLE h = Handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED ov{};
    if (op & LOCK_UN) return UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov) ? 0 : (errno = EINVAL, -1);
    DWORD flags = (op & LOCK_EX) ? LOCKFILE_EXCLUSIVE_LOCK : 0;
    if (op & LOCK_NB) flags |= LOCKFILE_FAIL_IMMEDIATELY;
    if (!LockFileEx(h, flags, 0, MAXDWORD, MAXDWORD, &ov)) { errno = EWOULDBLOCK; return -1; }
    return 0;
}

} // extern "C"

namespace host {

bool MakeSparse(int fd) {
    HANDLE h = Handle(fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD ret = 0;
    return DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret, nullptr) != 0;
}

int ReplaceFileAtomic(const char* from, const char* to) {
    if (MoveFileExW(Wide(from).c_str(), Wide(to).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
    SetErrnoFromWin32(GetLastError());
    return -1;
}

} // namespace host

#else

namespace host {
bool MakeSparse(int) { return true; }
int ReplaceFileAtomic(const char* from, const char* to) { return std::rename(from, to); }
}

#endif
