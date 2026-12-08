// aerospike-ce-xdr - CE XDR daemon. Small utilities: logging, byte buffers, sockets.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace cexdr {

//------------------------------------------------------------------------------
// Logging.
//

enum class Level { DEBUG, INFO, WARN, ERROR };

void log_set_level(Level lvl);
void logf(Level lvl, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

#define LOG_D(...) ::cexdr::logf(::cexdr::Level::DEBUG, __VA_ARGS__)
#define LOG_I(...) ::cexdr::logf(::cexdr::Level::INFO, __VA_ARGS__)
#define LOG_W(...) ::cexdr::logf(::cexdr::Level::WARN, __VA_ARGS__)
#define LOG_E(...) ::cexdr::logf(::cexdr::Level::ERROR, __VA_ARGS__)

extern std::atomic<bool> g_stop;

void sleep_ms(uint64_t ms);
uint64_t mono_ms();

//------------------------------------------------------------------------------
// Digest.
//

using Digest = std::array<uint8_t, 20>;

struct DigestHash {
	size_t operator()(const Digest& d) const {
		uint64_t h;
		std::memcpy(&h, d.data() + 4, 8);
		return (size_t)h;
	}
};

std::string hex(const uint8_t* p, size_t n);

//------------------------------------------------------------------------------
// Byte buffers - explicit endianness per call.
//

class Writer {
public:
	std::string b;

	void u8(uint8_t v) { b.push_back((char)v); }
	void u16le(uint16_t v) { raw_le(v, 2); }
	void u32le(uint32_t v) { raw_le(v, 4); }
	void u64le(uint64_t v) { raw_le(v, 8); }
	void u16be(uint16_t v) { raw_be(v, 2); }
	void u32be(uint32_t v) { raw_be(v, 4); }
	void u64be(uint64_t v) { raw_be(v, 8); }
	void bytes(const void* p, size_t n) { b.append((const char*)p, n); }
	void bytes(const std::string& s) { b.append(s); }
	void str8(const std::string& s) { u8((uint8_t)s.size()); bytes(s); }
	void str16(const std::string& s) { u16le((uint16_t)s.size()); bytes(s); }
	void str32(const std::string& s) { u32le((uint32_t)s.size()); bytes(s); }
	size_t size() const { return b.size(); }

	// LEB128 varint / zigzag-signed varint.
	void uv(uint64_t v) {
		while (v >= 0x80) { u8((uint8_t)(v | 0x80)); v >>= 7; }
		u8((uint8_t)v);
	}
	void sv(int64_t v) { uv(((uint64_t)v << 1) ^ (uint64_t)(v >> 63)); }
	void strv(const std::string& s) { uv(s.size()); bytes(s); }

	void put_be32_at(size_t at, uint32_t v) {
		for (int i = 3; i >= 0; i--) { b[at + (size_t)i] = (char)(v & 0xff); v >>= 8; }
	}

private:
	void raw_le(uint64_t v, int n) { for (int i = 0; i < n; i++) { u8((uint8_t)(v >> (8 * i))); } }
	void raw_be(uint64_t v, int n) { for (int i = n - 1; i >= 0; i--) { u8((uint8_t)(v >> (8 * i))); } }
};

class Reader {
public:
	Reader(const std::string& s) : p_((const uint8_t*)s.data()), e_(p_ + s.size()) {}
	Reader(const uint8_t* p, size_t n) : p_(p), e_(p + n) {}

	bool ok() const { return ok_; }
	size_t left() const { return (size_t)(e_ - p_); }

	uint8_t u8() { uint8_t v = 0; get(&v, 1); return v; }
	uint16_t u16le() { return (uint16_t)le(2); }
	uint32_t u32le() { return (uint32_t)le(4); }
	uint64_t u64le() { return le(8); }
	uint32_t u32be() { return (uint32_t)be(4); }

	std::string bytes(size_t n) {
		if (! ok_ || left() < n) { ok_ = false; return {}; }
		std::string s((const char*)p_, n);
		p_ += n;
		return s;
	}

	bool get(void* out, size_t n) {
		if (! ok_ || left() < n) { ok_ = false; std::memset(out, 0, n); return false; }
		std::memcpy(out, p_, n);
		p_ += n;
		return true;
	}

	uint64_t uv() {
		uint64_t v = 0;
		for (int shift = 0; shift < 64; shift += 7) {
			uint8_t c = u8();
			if (! ok_) { return 0; }
			v |= (uint64_t)(c & 0x7f) << shift;
			if ((c & 0x80) == 0) { return v; }
		}
		ok_ = false;
		return 0;
	}
	int64_t sv() { uint64_t z = uv(); return (int64_t)(z >> 1) ^ -(int64_t)(z & 1); }
	std::string strv() {
		uint64_t n = uv();
		if (n > left()) { ok_ = false; return {}; }
		return bytes((size_t)n);
	}

	Digest digest() { Digest d{}; get(d.data(), d.size()); return d; }
	std::string str8() { return bytes(u8()); }
	std::string str16() { return bytes(u16le()); }
	std::string str32() { return bytes(u32le()); }

private:
	uint64_t le(int n) {
		uint8_t t[8] = { 0 };
		if (! get(t, (size_t)n)) { return 0; }
		uint64_t v = 0;
		for (int i = n - 1; i >= 0; i--) { v = (v << 8) | t[i]; }
		return v;
	}

	uint64_t be(int n) {
		uint8_t t[8] = { 0 };
		if (! get(t, (size_t)n)) { return 0; }
		uint64_t v = 0;
		for (int i = 0; i < n; i++) { v = (v << 8) | t[i]; }
		return v;
	}

	const uint8_t* p_;
	const uint8_t* e_;
	bool ok_ = true;
};

//------------------------------------------------------------------------------
// Sockets (blocking, with timeouts).
//

bool parse_host_port(const std::string& s, std::string& host, int& port);
int tcp_connect(const std::string& host, int port, int timeout_ms);
int tcp_listen(const std::string& host, int port);
void set_timeouts(int fd, int timeout_ms);
void set_keepalive(int fd);
bool send_all(int fd, const void* p, size_t n);
bool recv_all(int fd, void* p, size_t n);
void close_fd(int& fd);

} // namespace cexdr
