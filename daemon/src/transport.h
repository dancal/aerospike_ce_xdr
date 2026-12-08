// aerospike-ce-xdr - daemon-to-daemon transport.
//
// A Conn is one TCP connection, optionally TLS (OpenSSL, mutual
// authentication) and optionally zstd-compressed:
//
//   frame:  u32le length (type + payload), u8 type, payload
//   type bit 7 set - payload is the next chunk of the connection's zstd
//   stream (flushed per frame, so it decodes on its own; the window spans
//   frames, so repeated set / bin names / values compress across batches).
//
// Each direction has its own compression context, so one thread may send
// while another receives (the inbound reader + acker). TLS calls are
// serialized by a mutex; with TLS the socket is non-blocking and waits are
// poll()s, so a pending read never blocks a write.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;
typedef struct ZSTD_CCtx_s ZSTD_CCtx;
typedef struct ZSTD_DCtx_s ZSTD_DCtx;

namespace cexdr {

struct Config;

constexpr uint8_t FRAME_COMPRESSED = 0x80;
constexpr uint32_t MAX_FRAME = 512u << 20;
// Until a connection has said who it is (HELLO) - and on the admin port -
// only small frames are read.
constexpr uint32_t MAX_FRAME_UNAUTH = 64u << 10;
constexpr size_t COMPRESS_MIN = 128; // smaller payloads go as they are

// Byte counters shared by the connections of one peer / direction.
struct ByteCounters {
	std::atomic<uint64_t> raw_out{ 0 };   // frames before compression
	std::atomic<uint64_t> wire_out{ 0 };  // frames as sent (TLS records excluded)
	std::atomic<uint64_t> raw_in{ 0 };
	std::atomic<uint64_t> wire_in{ 0 };
};

// Socket tuning for long fat networks (both ends of a peer link).
struct NetOpts {
	int buffer_bytes = 0;       // SO_SNDBUF / SO_RCVBUF (0 - kernel autotuning)
	std::string congestion;     // TCP_CONGESTION, e.g. "bbr" ("" - default)
};

void tune_socket(int fd, const NetOpts& o);

// A pre-shared key of a DC pair. TLS 1.3 external PSK (with ECDHE, so past
// traffic stays safe if a key leaks later); identity "<sending dc>.<key id>",
// key id = first 8 bytes of SHA-256 over the key (selects among rotation keys,
// reveals nothing about the key).
struct PskKey {
	std::string dc;       // the remote DC this key is shared with
	std::string key;      // 32 bytes
	std::string identity; // as sent by the connecting side
};

std::string psk_key_id(const std::string& key);

// Process-wide TLS contexts (built once from the config).
class Tls {
public:
	~Tls();

	bool init(const Config& cfg, std::string& err);
	bool enabled() const { return client_ != nullptr; }
	SSL_CTX* client() const { return client_; }
	SSL_CTX* server() const { return server_; }
	bool certs() const { return certs_; }

	// Key to connect to this peer with (nullptr - certificate auth).
	const PskKey* psk_for(const std::string& peer) const;
	// Inbound: key for an offered identity (nullptr - unknown).
	const PskKey* psk_find(const std::string& identity) const;

private:
	SSL_CTX* client_ = nullptr;
	SSL_CTX* server_ = nullptr;
	bool certs_ = false;
	std::map<std::string, PskKey> out_; // peer -> key used to connect
	std::map<std::string, PskKey> in_;  // identity -> key
};

class Conn {
public:
	Conn() = default;
	explicit Conn(int fd) : fd_(fd) {}
	~Conn();

	Conn(const Conn&) = delete;
	Conn& operator=(const Conn&) = delete;

	// TLS handshakes - on failure 'err' says why (the Conn is unusable).
	// psk: authenticate with this key (the server must accept it); else
	// expect_name: required DNS name / CN in the server's certificate.
	bool tls_connect(SSL_CTX* ctx, const PskKey* psk, const std::string& expect_name,
			std::string& err);
	bool tls_accept(SSL_CTX* ctx, std::string& err);
	bool tls() const { return ssl_ != nullptr; }
	// Inbound: the DC whose pre-shared key authenticated this link ("" - none).
	std::string psk_dc() const;
	// Does the peer's (verified) certificate carry this DNS name / CN?
	bool peer_cert_matches(const std::string& name) const;
	std::string peer_cert_subject() const;
	std::string tls_version() const;

	// Start compressing outgoing / decoding incoming frames.
	bool enable_zstd(int level) { return enable_zstd_send(level) && enable_zstd_recv(); }
	bool enable_zstd_send(int level);
	bool enable_zstd_recv();
	bool zstd() const { return cctx_ != nullptr; }

	bool send_frame(uint8_t type, const std::string& payload);
	bool recv_frame(uint8_t& type, std::string& payload);

	int fd() const { return fd_; }
	bool open() const { return fd_ >= 0; }
	void set_timeout_ms(int ms);
	// Largest frame recv_frame() accepts (as sent, and decompressed).
	void set_max_frame(uint32_t n) { max_frame_ = n; }
	// The handshake and every read (with TLS every write too) must be done
	// by then (mono ms; 0 - no deadline, only the idle timeout applies).
	void set_deadline(uint64_t at_mono_ms) { deadline_ms_ = at_mono_ms; }
	void shutdown(); // unblocks a reader in another thread
	void close();

	// Bytes before / after compression (TLS framing excluded) - also added
	// to 'stats' if set.
	ByteCounters own;
	ByteCounters* stats = nullptr;

private:
	bool write_all(const void* p, size_t n);
	bool read_all(void* p, size_t n);
	bool wait_io(bool want_write);
	void count(std::atomic<uint64_t> ByteCounters::* f, uint64_t n) {
		own.*f += n;
		if (stats != nullptr) { stats->*f += n; }
	}

	int fd_ = -1;
	int timeout_ms_ = 10000;
	uint32_t max_frame_ = MAX_FRAME;
	std::atomic<uint64_t> deadline_ms_{ 0 };
	SSL* ssl_ = nullptr;
	std::mutex ssl_lock_;
	ZSTD_CCtx* cctx_ = nullptr;
	ZSTD_DCtx* dctx_ = nullptr;
};

} // namespace cexdr
