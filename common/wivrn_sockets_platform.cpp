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

#include "wivrn_sockets_compat.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <vector>

#ifdef _WIN32

#include <chrono>
#include <cstdio>
#include <mswsock.h>

namespace
{
struct winsock
{
	winsock()
	{
		WSADATA data;
		if (int err = WSAStartup(MAKEWORD(2, 2), &data))
			throw std::system_error(err, std::system_category(), "WSAStartup");
	}
	~winsock()
	{
		WSACleanup();
	}
};

// Make sure Winsock is up before any static constructor of the program uses a socket
[[maybe_unused]] const int early_init = (wivrn::init_sockets(), 0);

std::vector<WSABUF> & to_wsabufs(const iovec * iov, size_t count)
{
	thread_local std::vector<WSABUF> bufs;
	bufs.resize(count);
	for (size_t i = 0; i < count; ++i)
	{
		bufs[i].buf = static_cast<char *>(iov[i].iov_base);
		bufs[i].len = static_cast<ULONG>(iov[i].iov_len);
	}
	return bufs;
}

size_t total_size(const iovec * iov, size_t count)
{
	size_t size = 0;
	for (size_t i = 0; i < count; ++i)
		size += iov[i].iov_len;
	return size;
}

// 1 if a receive would not block (data, or a closed/failed socket that recv will report), 0 if nothing is pending,
// -1 if WSAPoll itself failed (its error is left set for the caller to report)
int readable_now(int fd)
{
	WSAPOLLFD p{.fd = static_cast<SOCKET>(fd), .events = POLLRDNORM};
	int r = WSAPoll(&p, 1, 0);
	return r > 0 ? 1 : (r == 0 ? 0 : -1);
}
} // namespace

void wivrn::init_sockets()
{
	static winsock instance;
}

bool wivrn::buffers_full()
{
	return WSAGetLastError() == WSAENOBUFS;
}

bool wivrn::full_buffers::too_long()
{
	const int err = WSAGetLastError();
	long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
	                        std::chrono::steady_clock::now().time_since_epoch())
	                        .count();
	long long since = 0;
	if (not since_ms.compare_exchange_strong(since, now))
		now = std::max(now, since); // `since` now holds the start another call recorded
	else
		since = now;
	long long last = last_line_ms.load();
	if (now - last >= 1000 and last_line_ms.compare_exchange_strong(last, now))
		std::fprintf(stderr, "%s: the system's buffers are full; failing that way for %lld ms\n", what, now - since);
	const bool lasting = now - since >= 5000;
	if (lasting)
		since_ms.store(0); // a failure now; a later one starts its own count
	WSASetLastError(err);  // the caller's throw names this error, not one the clock or the line left
	return lasting;
}

void wivrn::full_buffers::cleared()
{
	since_ms.store(0);
}

std::system_error wivrn::socket_error(const char * what)
{
	int err = WSAGetLastError();
	if (what)
		return std::system_error(err, std::system_category(), what);
	return std::system_error(err, std::system_category());
}

ssize_t wivrn::recv_nonblocking(int fd, void * buffer, size_t size)
{
	int ready = readable_now(fd);
	if (ready < 0)
		return -1; // WSAPoll's own error stays set: a real failure, never taken for "would block"
	if (ready == 0)
	{
		WSASetLastError(WSAEWOULDBLOCK);
		return -1;
	}
	return ::recv(static_cast<SOCKET>(fd), static_cast<char *>(buffer), static_cast<int>(std::min<size_t>(size, INT_MAX)), 0);
}

int wivrn::close_socket(int fd)
{
	return ::closesocket(static_cast<SOCKET>(fd));
}

void wivrn::set_dual_stack(int fd)
{
	DWORD v6only = 0;
	::setsockopt(static_cast<SOCKET>(fd), IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&v6only), sizeof(v6only));
}

ssize_t writev(int fd, const iovec * iov, int iovcnt)
{
	auto & bufs = to_wsabufs(iov, iovcnt);
	DWORD sent = 0;
	if (WSASend(static_cast<SOCKET>(fd), bufs.data(), static_cast<DWORD>(bufs.size()), &sent, 0, nullptr, nullptr) == SOCKET_ERROR)
		return -1;
	return sent;
}

ssize_t sendmsg(int fd, const msghdr * msg, int /*flags*/)
{
	// WiVRn only sends on connected sockets, msg_name is not used
	return writev(fd, msg->msg_iov, static_cast<int>(msg->msg_iovlen));
}

int sendmmsg(int fd, mmsghdr * msgvec, unsigned int vlen, int flags)
{
	unsigned int i = 0;
	for (; i < vlen; ++i)
	{
		ssize_t sent = sendmsg(fd, &msgvec[i].msg_hdr, flags);
		if (sent < 0)
		{
			if (i == 0)
				return -1;
			break;
		}
		msgvec[i].msg_len = static_cast<unsigned int>(sent);
	}
	return static_cast<int>(i);
}

int recvmmsg(int fd, mmsghdr * msgvec, unsigned int vlen, int flags, void * /*timeout*/)
{
	unsigned int i = 0;
	while (i < vlen)
	{
		// The first message honours MSG_DONTWAIT, the following ones never block (MSG_WAITFORONE semantics)
		int ready = (i > 0 or (flags & MSG_DONTWAIT)) ? readable_now(fd) : 1;
		if (ready <= 0)
		{
			if (i == 0)
			{
				if (ready == 0) // nothing pending; a WSAPoll failure keeps its own error
					WSASetLastError(WSAEWOULDBLOCK);
				return -1;
			}
			break;
		}

		msghdr & hdr = msgvec[i].msg_hdr;
		auto & bufs = to_wsabufs(hdr.msg_iov, hdr.msg_iovlen);
		DWORD received = 0;
		DWORD recv_flags = 0;
		hdr.msg_flags = 0;
		if (WSARecv(static_cast<SOCKET>(fd), bufs.data(), static_cast<DWORD>(bufs.size()), &received, &recv_flags, nullptr, nullptr) == SOCKET_ERROR)
		{
			int err = WSAGetLastError();
			if (err == WSAEMSGSIZE)
			{
				// Datagram larger than the buffer: POSIX truncates and flags it
				received = static_cast<DWORD>(total_size(hdr.msg_iov, hdr.msg_iovlen));
				hdr.msg_flags |= MSG_TRUNC;
			}
			else if (err == WSAECONNRESET)
			{
				// ICMP port unreachable for an earlier send, not an error on the receive side
				if (i == 0 and not(flags & MSG_DONTWAIT))
					continue;
				if (i == 0)
				{
					WSASetLastError(WSAEWOULDBLOCK);
					return -1;
				}
				break;
			}
			else
			{
				if (i == 0)
					return -1;
				break;
			}
		}
		msgvec[i].msg_len = received;
		++i;
	}
	return static_cast<int>(i);
}

int fcntl(int fd, int cmd, int arg)
{
	if (cmd == F_SETFD)
	{
		DWORD flags = (arg & FD_CLOEXEC) ? 0 : HANDLE_FLAG_INHERIT;
		if (SetHandleInformation(reinterpret_cast<HANDLE>(static_cast<SOCKET>(fd)), HANDLE_FLAG_INHERIT, flags))
			return 0;
	}
	WSASetLastError(WSAEINVAL);
	return -1;
}

int poll(pollfd * fds, unsigned long nfds, int timeout)
{
	thread_local std::vector<WSAPOLLFD> entries;
	entries.assign(fds, fds + nfds);

	bool any_valid = false;
	for (auto & entry: entries)
	{
		// POSIX callers leave unused slots zeroed or set to -1: WSAPoll must not see them
		if (entry.events == 0 or entry.fd == INVALID_SOCKET)
			entry.fd = INVALID_SOCKET;
		else
			any_valid = true;
		// Winsock's POLLIN includes POLLRDBAND (urgent data), which a plain recv never consumes: once urgent data came,
		// every poll would return at once while every receive said "would block". Linux's POLLIN leaves TCP urgent data
		// out (it reports it as POLLPRI), so ask for normal data only; the callers' (revents & POLLIN) still matches
		// POLLRDNORM
		if (entry.events & POLLIN)
			entry.events = static_cast<SHORT>((entry.events & ~POLLIN) | POLLRDNORM);
		entry.revents = 0;
	}

	int r;
	if (any_valid)
	{
		// The system's buffers full (seen on a PC short of memory) is neither an event nor yet a failure: WSAPoll is
		// asked again after a millisecond or so (Sleep(1), up to the system's timer tick where it isn't raised), within
		// the caller's timeout, until such failures in this thread have lasted 5 s; then it fails, as before
		static thread_local wivrn::full_buffers poll_full{"poll"};
		const auto start = std::chrono::steady_clock::now();
		while (true)
		{
			int left = timeout;
			if (timeout > 0)
			{
				auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
				left = static_cast<int>(std::max<long long>(0, timeout - spent));
			}
			r = WSAPoll(entries.data(), nfds, left);
			if (r >= 0)
			{
				poll_full.cleared();
				break;
			}
			if (not wivrn::buffers_full() or poll_full.too_long())
				break;
			for (auto & entry: entries)
				entry.revents = 0;
			if (timeout >= 0 and std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(timeout))
			{
				r = 0; // the caller's time is up, with nothing seen
				break;
			}
			Sleep(1);
		}
	}
	else
	{
		// WSAPoll rejects an empty set, POSIX poll just waits
		if (timeout > 0)
			Sleep(timeout);
		r = 0;
	}

	for (unsigned long i = 0; i < nfds; ++i)
		fds[i].revents = entries[i].revents;
	return r;
}

#else

void wivrn::init_sockets() {}

std::system_error wivrn::socket_error(const char * what)
{
	int err = errno;
	if (what)
		return std::system_error(err, std::generic_category(), what);
	return std::system_error(err, std::generic_category());
}

ssize_t wivrn::recv_nonblocking(int fd, void * buffer, size_t size)
{
	return ::recv(fd, buffer, size, MSG_DONTWAIT);
}

int wivrn::close_socket(int fd)
{
	return ::close(fd);
}

void wivrn::set_dual_stack(int) {}

#endif
