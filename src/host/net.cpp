#include "host/net.h"
#include <mutex>

namespace host::net {

void Init() {
#if defined(_WIN32)
    static std::once_flag once;
    std::call_once(once, [] { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); });
#endif
}

int OpenSocket(int family, int type, int protocol) {
    Init();
#if defined(_WIN32)
    const SOCKET s = ::socket(family, type, protocol);
    return s == INVALID_SOCKET ? -1 : int(s);
#else
    return ::socket(family, type, protocol);
#endif
}

void CloseSocket(int fd) {
    if (fd < 0) return;
#if defined(_WIN32)
    ::closesocket(SOCKET(fd));
#else
    ::close(fd);
#endif
}

bool SetNonBlocking(int fd) {
#if defined(_WIN32)
    u_long on = 1;
    return ::ioctlsocket(SOCKET(fd), FIONBIO, &on) == 0;
#else
    const int fl = ::fcntl(fd, F_GETFL, 0);
    return fl >= 0 && ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
#endif
}

int Poll(pollfd* fds, nfds_t n, int timeoutMs) {
#if defined(_WIN32)
    return ::WSAPoll(fds, ULONG(n), timeoutMs);
#else
    return ::poll(fds, n, timeoutMs);
#endif
}

int LastError() {
#if defined(_WIN32)
    return ::WSAGetLastError();
#else
    return errno;
#endif
}

bool WouldBlock(int e) {
#if defined(_WIN32)
    return e == WSAEWOULDBLOCK;
#else
    return e == EAGAIN || e == EWOULDBLOCK;
#endif
}

bool InProgress(int e) {
#if defined(_WIN32)
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
#else
    return e == EINPROGRESS;
#endif
}

#if defined(_WIN32)
long Send(int fd, const void* buf, size_t len) { return ::send(SOCKET(fd), static_cast<const char*>(buf), int(len), 0); }
long Recv(int fd, void* buf, size_t len) { return ::recv(SOCKET(fd), static_cast<char*>(buf), int(len), 0); }
long SendTo(int fd, const void* buf, size_t len, const sockaddr* to, socklen_t toLen) {
    return ::sendto(SOCKET(fd), static_cast<const char*>(buf), int(len), 0, to, toLen);
}
long RecvFrom(int fd, void* buf, size_t len, sockaddr* from, socklen_t* fromLen) {
    return ::recvfrom(SOCKET(fd), static_cast<char*>(buf), int(len), 0, from, fromLen);
}
#else
long Send(int fd, const void* buf, size_t len) { return ::send(fd, buf, len, MSG_NOSIGNAL); }
long Recv(int fd, void* buf, size_t len) { return ::recv(fd, buf, len, 0); }
long SendTo(int fd, const void* buf, size_t len, const sockaddr* to, socklen_t toLen) { return ::sendto(fd, buf, len, MSG_NOSIGNAL, to, toLen); }
long RecvFrom(int fd, void* buf, size_t len, sockaddr* from, socklen_t* fromLen) { return ::recvfrom(fd, buf, len, 0, from, fromLen); }
#endif

} // namespace host::net
