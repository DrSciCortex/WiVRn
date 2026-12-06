/*
 * WiVRn VR streaming
 * Copyright (C) 2026  AvatarAgentFramework contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

// Socket platform layer.
//
// On POSIX this only pulls in the BSD socket headers. On Windows it maps the small subset of the POSIX socket API
// that WiVRn uses (writev, sendmsg, sendmmsg, recvmmsg, poll, MSG_DONTWAIT, FD_CLOEXEC) onto Winsock2, so that the
// socket code keeps a single implementation. Socket handles are kept in an int: Windows guarantees that kernel
// handles, sockets included, fit in 32 bits.

#pragma once

#include <system_error>

#ifdef _WIN32

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstddef>
#include <cstdint>

#ifndef _SSIZE_T_DEFINED
#define _SSIZE_T_DEFINED
typedef intptr_t ssize_t; // same type as Monado's definition
#endif

// Emulated with a zero-timeout poll before each receive
#define MSG_DONTWAIT 0x40000000
// Windows never raises SIGPIPE
#define MSG_NOSIGNAL 0
#ifndef MSG_TRUNC
#define MSG_TRUNC 0x0100
#endif
#define SHUT_RDWR SD_BOTH

#define F_SETFD 2
#define FD_CLOEXEC 1

struct iovec
{
	void * iov_base;
	size_t iov_len;
};

struct msghdr
{
	void * msg_name;
	socklen_t msg_namelen;
	iovec * msg_iov;
	size_t msg_iovlen;
	void * msg_control;
	size_t msg_controllen;
	int msg_flags;
};

struct mmsghdr
{
	msghdr msg_hdr;
	unsigned int msg_len;
};

// POSIX-shaped wrappers over Winsock. They set errno-compatible state through WSASetLastError, so callers report
// failures with wivrn::socket_error() on both platforms.
ssize_t writev(int fd, const iovec * iov, int iovcnt);
ssize_t sendmsg(int fd, const msghdr * msg, int flags);
int sendmmsg(int fd, mmsghdr * msgvec, unsigned int vlen, int flags);
// Only MSG_DONTWAIT is supported in flags, the timeout must be null
int recvmmsg(int fd, mmsghdr * msgvec, unsigned int vlen, int flags, void * timeout);
// Only F_SETFD/FD_CLOEXEC is supported: marks the socket as not inheritable by child processes
int fcntl(int fd, int cmd, int arg);
// WSAPoll, ignoring entries that have no requested events (POSIX callers leave them zeroed); a WSAPoll that finds the
// system's buffers full is asked again (wivrn::full_buffers) within the timeout, until that has lasted 5 s
int poll(pollfd * fds, unsigned long nfds, int timeout);

#include <atomic>

namespace wivrn
{
// A call that fails because the system's buffers are full (WSAENOBUFS, seen on a PC short of memory) is a
// moment's shortage, not yet a failure of the connection. One clock per kind of call and per thread (each user keeps it
// thread_local, so that another thread's calls, such as an idle loop's poll, never end or take this thread's count):
// too_long() is false while such failures, with none of that kind getting through in this thread, have lasted less than
// 5 s, and says so on stderr at most once a second; from 5 s it is true (a failure after all, as before) and the count
// starts again. cleared() ends the count once a call of that kind gets through. Both keep the thread's last socket error
struct full_buffers
{
	const char * what;
	std::atomic<long long> since_ms{0}; // steady-clock ms; 0: not now
	std::atomic<long long> last_line_ms{0};
	bool too_long();
	void cleared();
};

// True if the socket call that just failed found the system's buffers full (WSAENOBUFS)
bool buffers_full();
} // namespace wivrn

#else

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#endif

namespace wivrn
{
// Exception describing the last failed socket call (errno on POSIX, WSAGetLastError on Windows)
std::system_error socket_error(const char * what = nullptr);

// Receive without blocking: returns -1 with a "would block" socket error when no data is available
ssize_t recv_nonblocking(int fd, void * buffer, size_t size);

int close_socket(int fd);

// Windows only: Winsock must be initialised once per process; no-op elsewhere
void init_sockets();

// Windows only: IPv6 sockets are IPv6-only by default there, WiVRn expects dual-stack sockets as on Linux
void set_dual_stack(int fd);
} // namespace wivrn
