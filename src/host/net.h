// The BSD sockets the emulator uses (UDP and TCP over IPv4, non-blocking, polled), the same on Linux and Windows.
// A socket is an int (on Windows the SOCKET handle, which fits). Errors: host::net::LastError() and the
// predicates below, in place of errno.
#pragma once
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
using nfds_t = unsigned long;
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <sys/types.h>

namespace host::net {

// Starts the socket library once (Windows: WSAStartup). Every function here calls it; harmless to call again.
void Init();

int OpenSocket(int family, int type, int protocol);   // -1 on failure
void CloseSocket(int fd);
bool SetNonBlocking(int fd);
int Poll(pollfd* fds, nfds_t n, int timeoutMs);

int LastError();                 // errno, or WSAGetLastError()
bool WouldBlock(int error);      // EAGAIN / EWOULDBLOCK (WSAEWOULDBLOCK)
bool InProgress(int error);      // a non-blocking connect under way: EINPROGRESS (WSAEWOULDBLOCK, WSAEINPROGRESS)

// send / recv / sendto / recvfrom with the length types each system wants.
long Send(int fd, const void* buf, size_t len);
long Recv(int fd, void* buf, size_t len);
long SendTo(int fd, const void* buf, size_t len, const sockaddr* to, socklen_t toLen);
long RecvFrom(int fd, void* buf, size_t len, sockaddr* from, socklen_t* fromLen);

} // namespace host::net
