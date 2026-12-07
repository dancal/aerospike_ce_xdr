#include "util.h"

#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <thread>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace cexdr {

std::atomic<bool> g_stop{ false };

static Level g_level = Level::INFO;
static std::mutex g_log_lock;

void
log_set_level(Level lvl)
{
	g_level = lvl;
}

void
logf(Level lvl, const char* fmt, ...)
{
	if (lvl < g_level) {
		return;
	}

	static const char* names[] = { "DEBUG", "INFO", "WARNING", "ERROR" };

	char msg[2048];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	struct timeval tv;
	gettimeofday(&tv, nullptr);

	struct tm tm;
	gmtime_r(&tv.tv_sec, &tm);

	char ts[64];
	strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);

	std::lock_guard<std::mutex> g(g_log_lock);
	fprintf(stderr, "%s.%03ld GMT %s: %s\n", ts, (long)(tv.tv_usec / 1000),
			names[(int)lvl], msg);
	fflush(stderr);
}

void
sleep_ms(uint64_t ms)
{
	// Sleep in slices so shutdown is prompt.
	while (ms != 0 && ! g_stop.load()) {
		uint64_t s = ms < 50 ? ms : 50;
		std::this_thread::sleep_for(std::chrono::milliseconds(s));
		ms -= s;
	}
}

uint64_t
mono_ms()
{
	return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string
hex(const uint8_t* p, size_t n)
{
	static const char* d = "0123456789abcdef";
	std::string s;

	for (size_t i = 0; i < n; i++) {
		s.push_back(d[p[i] >> 4]);
		s.push_back(d[p[i] & 0xf]);
	}

	return s;
}

bool
parse_host_port(const std::string& s, std::string& host, int& port)
{
	size_t c = s.rfind(':');

	if (c == std::string::npos || c == 0 || c + 1 >= s.size()) {
		return false;
	}

	host = s.substr(0, c);
	port = atoi(s.c_str() + c + 1);

	return port > 0 && port < 65536;
}

void
set_timeouts(int fd, int timeout_ms)
{
	struct timeval tv;

	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

void
set_keepalive(int fd)
{
	int one = 1, idle = 5, intvl = 2, cnt = 3;

	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
}

int
tcp_connect(const std::string& host, int port, int timeout_ms)
{
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	struct addrinfo* res = nullptr;
	std::string ps = std::to_string(port);

	if (getaddrinfo(host.c_str(), ps.c_str(), &hints, &res) != 0) {
		return -1;
	}

	int fd = -1;

	for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);

		if (fd < 0) {
			continue;
		}

		int fl = fcntl(fd, F_GETFL, 0);
		fcntl(fd, F_SETFL, fl | O_NONBLOCK);

		int rv = connect(fd, ai->ai_addr, ai->ai_addrlen);

		if (rv != 0 && errno == EINPROGRESS) {
			struct pollfd pfd = { fd, POLLOUT, 0 };

			if (poll(&pfd, 1, timeout_ms) == 1) {
				int err = 0;
				socklen_t len = sizeof(err);
				getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
				rv = err == 0 ? 0 : -1;
			}
			else {
				rv = -1;
			}
		}

		if (rv == 0) {
			fcntl(fd, F_SETFL, fl);
			int one = 1;
			setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
			set_timeouts(fd, timeout_ms);
			break;
		}

		close(fd);
		fd = -1;
	}

	freeaddrinfo(res);

	return fd;
}

int
tcp_listen(const std::string& host, int port)
{
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0) {
		return -1;
	}

	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);

	if (host.empty() || host == "0.0.0.0" || host == "*") {
		sa.sin_addr.s_addr = htonl(INADDR_ANY);
	}
	else if (inet_pton(AF_INET, host.c_str(), &sa.sin_addr) != 1) {
		close(fd);
		return -1;
	}

	if (bind(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0 || listen(fd, 64) != 0) {
		close(fd);
		return -1;
	}

	return fd;
}

bool
send_all(int fd, const void* p, size_t n)
{
	const uint8_t* b = (const uint8_t*)p;

	while (n != 0) {
		ssize_t rv = send(fd, b, n, MSG_NOSIGNAL);

		if (rv < 0 && errno == EINTR) {
			continue;
		}

		if (rv <= 0) {
			return false;
		}

		b += rv;
		n -= (size_t)rv;
	}

	return true;
}

bool
recv_all(int fd, void* p, size_t n)
{
	uint8_t* b = (uint8_t*)p;

	while (n != 0) {
		ssize_t rv = recv(fd, b, n, 0);

		if (rv < 0 && errno == EINTR) {
			continue;
		}

		if (rv <= 0) {
			return false;
		}

		b += rv;
		n -= (size_t)rv;
	}

	return true;
}

void
close_fd(int& fd)
{
	if (fd >= 0) {
		close(fd);
		fd = -1;
	}
}

} // namespace cexdr
