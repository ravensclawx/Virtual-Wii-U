// The POSIX file calls the emulator uses (open/read/write/close, pread/pwrite, fsync, ftruncate, a read-only
// mmap, mkdtemp, flock), the same on Linux and Windows. Linux: the system's own. Windows (MinGW, UCRT): the C
// runtime's open/read/write/close, files always in binary mode, and the rest in host/win32/posix.cpp.
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#if defined(_WIN32)
#include <io.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

#ifndef O_CLOEXEC
#define O_CLOEXEC O_NOINHERIT
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_NOCTTY
#define O_NOCTTY 0
#endif

#define PROT_READ 1
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FAILED ((void*)-1)

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

extern "C" {
ssize_t pread(int fd, void* buf, size_t count, off_t offset);
ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset);
int fsync(int fd);
// Read-only views only (PROT_READ), MAP_PRIVATE or MAP_SHARED alike.
void* mmap(void* addr, size_t length, int prot, int flags, int fd, off_t offset);
int munmap(void* addr, size_t length);
char* mkdtemp(char* tmpl);
int flock(int fd, int operation);
}
#else
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace host {

// Marks a file sparse, so that a large image file takes disk space only where it is written (Linux: every file
// already is; Windows: NTFS needs the flag). True if the file is sparse afterwards.
bool MakeSparse(int fd);

// Renames `from` to `to`, replacing `to` if it exists, atomically where the system can (rename(2); Windows:
// MoveFileEx with MOVEFILE_REPLACE_EXISTING). 0, or -1 with errno set.
int ReplaceFileAtomic(const char* from, const char* to);

} // namespace host
