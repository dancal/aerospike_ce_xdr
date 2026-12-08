#include "transport.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <zstd.h>

#include "config.h"
#include "util.h"

namespace cexdr {

void
tune_socket(int fd, const NetOpts& o)
{
	if (fd < 0) {
		return;
	}

	if (o.buffer_bytes > 0) {
		int v = o.buffer_bytes;

		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &v, sizeof(v));
		setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &v, sizeof(v));
	}

	if (! o.congestion.empty() &&
			setsockopt(fd, IPPROTO_TCP, TCP_CONGESTION, o.congestion.data(),
					(socklen_t)o.congestion.size()) != 0) {
		static std::atomic<bool> warned{ false };

		if (! warned.exchange(true)) {
			LOG_W("tcp-congestion %s not available (%s) - using the kernel default",
					o.congestion.c_str(), strerror(errno));
		}
	}

	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

//------------------------------------------------------------------------------
// TLS contexts.
//

namespace {

std::string
ssl_errors()
{
	std::string s;
	unsigned long e;

	while ((e = ERR_get_error()) != 0) {
		char buf[256];

		ERR_error_string_n(e, buf, sizeof(buf));

		if (! s.empty()) {
			s += "; ";
		}

		s += buf;
	}

	return s.empty() ? "unknown TLS error" : s;
}

SSL_CTX*
make_ctx(bool server, const Config& cfg, std::string& err)
{
	SSL_CTX* ctx = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());

	if (ctx == nullptr) {
		err = ssl_errors();
		return nullptr;
	}

	auto fail = [&](const std::string& what) {
		err = what + ": " + ssl_errors();
		SSL_CTX_free(ctx);
		return nullptr;
	};

	// PSK links are TLS 1.3 only; 1.2 is possible for certificate links.
	int min = cfg.tls_min_version == "1.2" && ! cfg.tls_cert.empty() ?
			TLS1_2_VERSION : TLS1_3_VERSION;

	SSL_CTX_set_min_proto_version(ctx, min);
	SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION |
			SSL_OP_NO_TICKET | SSL_OP_CIPHER_SERVER_PREFERENCE);
	SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE |
			SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

	// No session resumption: every connection authenticates in full (key
	// or certificate). SSL_OP_NO_TICKET alone leaves TLS 1.3 stateful
	// tickets on.
	SSL_CTX_set_num_tickets(ctx, 0);
	SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);

	// TLS 1.2 (only if allowed): forward-secret AEAD suites only.
	if (min == TLS1_2_VERSION && SSL_CTX_set_cipher_list(ctx,
			"ECDHE+AESGCM:ECDHE+CHACHA20:!aNULL:!eNULL:!MD5:!SHA1") != 1) {
		return fail("tls cipher list");
	}

	// A PSK is bound to one hash (SHA-256): only suites of that hash may be
	// chosen, or the server falls back to a certificate handshake.
	if (! cfg.peer_keys.empty() && SSL_CTX_set_ciphersuites(ctx,
			"TLS_AES_128_GCM_SHA256:TLS_CHACHA20_POLY1305_SHA256") != 1) {
		return fail("tls 1.3 ciphersuites");
	}

	if (! cfg.tls_cert.empty()) {
		if (SSL_CTX_use_certificate_chain_file(ctx, cfg.tls_cert.c_str()) != 1) {
			return fail("tls-cert " + cfg.tls_cert);
		}

		if (SSL_CTX_use_PrivateKey_file(ctx, cfg.tls_key.c_str(), SSL_FILETYPE_PEM) != 1) {
			return fail("tls-key " + cfg.tls_key);
		}

		if (SSL_CTX_check_private_key(ctx) != 1) {
			return fail("tls-key does not match tls-cert");
		}

		if (SSL_CTX_load_verify_locations(ctx, cfg.tls_ca.c_str(), nullptr) != 1) {
			return fail("tls-ca " + cfg.tls_ca);
		}
	}

	// Mutual authentication: both ends present a certificate the CA signed -
	// or (PSK handshake) prove they hold the pair's key. Without tls-ca no
	// certificate verifies, so only PSK links come up.
	SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER |
			(server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0), nullptr);
	SSL_CTX_set_verify_depth(ctx, 4);

	// A PSK handshake is a "resumption" - with peer verification on, OpenSSL
	// requires a session id context.
	static const unsigned char sid_ctx[] = "aerospike-ce-xdr";

	if (server && SSL_CTX_set_session_id_context(ctx, sid_ctx, sizeof(sid_ctx) - 1) != 1) {
		return fail("tls session id context");
	}

	return ctx;
}

// TLS_AES_128_GCM_SHA256 - the suite the PSK is bound to (both ends).
SSL_SESSION*
psk_session(SSL* ssl, const std::string& key)
{
	static const unsigned char suite[2] = { 0x13, 0x01 };
	const SSL_CIPHER* c = SSL_CIPHER_find(ssl, suite);
	SSL_SESSION* s = SSL_SESSION_new();

	if (c == nullptr || s == nullptr ||
			SSL_SESSION_set1_master_key(s, (const unsigned char*)key.data(),
					key.size()) != 1 ||
			SSL_SESSION_set_cipher(s, c) != 1 ||
			SSL_SESSION_set_protocol_version(s, TLS1_3_VERSION) != 1) {
		SSL_SESSION_free(s);
		return nullptr;
	}

	return s;
}

int
psk_use_session_cb(SSL* ssl, const EVP_MD* md, const unsigned char** id,
		size_t* idlen, SSL_SESSION** sess)
{
	const PskKey* k = (const PskKey*)SSL_get_app_data(ssl);
	SSL_SESSION* s = k != nullptr ? psk_session(ssl, k->key) : nullptr;

	// md is set on the second ClientHello after a HelloRetryRequest: the
	// server then fixed the hash - ours is SHA-256. (Compare by type: the
	// objects differ between the legacy and the provider-fetched digest.)
	if (s == nullptr || (md != nullptr && EVP_MD_type(md) != NID_sha256)) {
		SSL_SESSION_free(s);
		*id = nullptr;
		*idlen = 0;
		*sess = nullptr;
		return 1;
	}

	*id = (const unsigned char*)k->identity.data();
	*idlen = k->identity.size();
	*sess = s;
	return 1;
}

int
psk_find_session_cb(SSL* ssl, const unsigned char* identity, size_t identity_len,
		SSL_SESSION** sess)
{
	const Tls* tls = (const Tls*)SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl));
	const PskKey* k = tls != nullptr ?
			tls->psk_find(std::string((const char*)identity, identity_len)) : nullptr;

	*sess = nullptr;

	if (k == nullptr) {
		return 1; // unknown - no PSK (and no certificate either: handshake fails)
	}

	*sess = psk_session(ssl, k->key);

	if (*sess == nullptr) {
		return 0;
	}

	SSL_set_app_data(ssl, (void*)k);
	return 1;
}

} // namespace

std::string
psk_key_id(const std::string& key)
{
	static const char label[] = "aerospike-ce-xdr psk id v1";
	unsigned char md[32];
	unsigned int n = 0;
	EVP_MD_CTX* c = EVP_MD_CTX_new();

	EVP_DigestInit_ex(c, EVP_sha256(), nullptr);
	EVP_DigestUpdate(c, label, sizeof(label) - 1);
	EVP_DigestUpdate(c, key.data(), key.size());
	EVP_DigestFinal_ex(c, md, &n);
	EVP_MD_CTX_free(c);

	return hex(md, 8);
}

const PskKey*
Tls::psk_for(const std::string& peer) const
{
	auto it = out_.find(peer);
	return it == out_.end() ? nullptr : &it->second;
}

const PskKey*
Tls::psk_find(const std::string& identity) const
{
	auto it = in_.find(identity);
	return it == in_.end() ? nullptr : &it->second;
}

Tls::~Tls()
{
	SSL_CTX_free(client_);
	SSL_CTX_free(server_);
}

bool
Tls::init(const Config& cfg, std::string& err)
{
	if (! cfg.tls_on()) {
		return true; // plaintext
	}

	OPENSSL_init_ssl(0, nullptr);

	if ((server_ = make_ctx(true, cfg, err)) == nullptr ||
			(client_ = make_ctx(false, cfg, err)) == nullptr) {
		SSL_CTX_free(server_);
		server_ = nullptr;
		return false;
	}

	certs_ = ! cfg.tls_cert.empty();

	for (const auto& kv : cfg.peer_keys) {
		for (size_t i = 0; i < kv.second.size(); i++) {
			const std::string& key = kv.second[i];
			std::string id = psk_key_id(key);

			// They connect to us as "<their dc>.<id>" ...
			in_[kv.first + "." + id] = PskKey{ kv.first, key, kv.first + "." + id };

			// ... and we to them as "<our dc>.<id of the first key>".
			if (i == 0) {
				out_[kv.first] = PskKey{ kv.first, key, cfg.dc_name + "." + id };
			}
		}
	}

	if (! in_.empty()) {
		SSL_CTX_set_app_data(server_, this);
		SSL_CTX_set_psk_find_session_callback(server_, psk_find_session_cb);
	}

	return true;
}

//------------------------------------------------------------------------------
// Conn.
//

Conn::~Conn()
{
	close();
}

void
Conn::close()
{
	if (ssl_ != nullptr) {
		SSL_free(ssl_);
		ssl_ = nullptr;
	}

	ZSTD_freeCCtx(cctx_);
	ZSTD_freeDCtx(dctx_);
	cctx_ = nullptr;
	dctx_ = nullptr;
	close_fd(fd_);
}

void
Conn::shutdown()
{
	if (fd_ >= 0) {
		::shutdown(fd_, SHUT_RDWR);
	}
}

void
Conn::set_timeout_ms(int ms)
{
	timeout_ms_ = ms;

	if (ssl_ == nullptr) {
		set_timeouts(fd_, ms);
	}
}

bool
Conn::wait_io(bool want_write)
{
	struct pollfd pfd = { fd_, (short)(want_write ? POLLOUT : POLLIN), 0 };

	while (true) {
		int ms = timeout_ms_;
		uint64_t deadline = deadline_ms_.load();

		if (deadline != 0) {
			uint64_t now = mono_ms();

			if (now >= deadline) {
				return false;
			}

			if (ms < 0 || deadline - now < (uint64_t)ms) {
				ms = (int)(deadline - now);
			}
		}

		int rv = poll(&pfd, 1, ms);

		if (rv < 0 && errno == EINTR) {
			continue;
		}

		return rv == 1;
	}
}

bool
Conn::tls_connect(SSL_CTX* ctx, const PskKey* psk, const std::string& expect_name,
		std::string& err)
{
	ssl_ = SSL_new(ctx);

	if (ssl_ == nullptr || SSL_set_fd(ssl_, fd_) != 1) {
		err = ssl_errors();
		return false;
	}

	if (psk != nullptr) {
		SSL_set_app_data(ssl_, (void*)psk);
		SSL_set_psk_use_session_callback(ssl_, psk_use_session_cb);
	}
	else if (! expect_name.empty()) {
		SSL_set_hostflags(ssl_, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);

		if (SSL_set1_host(ssl_, expect_name.c_str()) != 1) {
			err = ssl_errors();
			return false;
		}

		SSL_set_tlsext_host_name(ssl_, expect_name.c_str());
	}

	fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL, 0) | O_NONBLOCK);

	while (true) {
		int rv = SSL_connect(ssl_);

		if (rv == 1) {
			// The server must have taken our key - not fallen back to a
			// certificate.
			if (psk != nullptr && SSL_session_reused(ssl_) != 1) {
				err = "peer did not accept our peer-key";
				return false;
			}

			return true;
		}

		int e = SSL_get_error(ssl_, rv);

		if ((e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) &&
				wait_io(e == SSL_ERROR_WANT_WRITE)) {
			continue;
		}

		long vr = SSL_get_verify_result(ssl_);

		err = vr != X509_V_OK ?
				std::string("certificate: ") + X509_verify_cert_error_string(vr) :
				(e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE ?
						"handshake timeout" : ssl_errors());
		return false;
	}
}

bool
Conn::tls_accept(SSL_CTX* ctx, std::string& err)
{
	ssl_ = SSL_new(ctx);

	if (ssl_ == nullptr || SSL_set_fd(ssl_, fd_) != 1) {
		err = ssl_errors();
		return false;
	}

	fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL, 0) | O_NONBLOCK);

	while (true) {
		int rv = SSL_accept(ssl_);

		if (rv == 1) {
			return true;
		}

		int e = SSL_get_error(ssl_, rv);

		if ((e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) &&
				wait_io(e == SSL_ERROR_WANT_WRITE)) {
			continue;
		}

		long vr = SSL_get_verify_result(ssl_);

		err = vr != X509_V_OK ?
				std::string("client certificate: ") + X509_verify_cert_error_string(vr) :
				(e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE ?
						"handshake timeout" : ssl_errors());
		return false;
	}
}

bool
Conn::peer_cert_matches(const std::string& name) const
{
	if (ssl_ == nullptr) {
		return false;
	}

	X509* cert = SSL_get_peer_certificate(ssl_);

	if (cert == nullptr) {
		return false;
	}

	bool ok = X509_check_host(cert, name.data(), name.size(),
			X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS, nullptr) == 1;

	X509_free(cert);

	return ok;
}

std::string
Conn::psk_dc() const
{
	if (ssl_ == nullptr || SSL_session_reused(ssl_) != 1) {
		return "";
	}

	const PskKey* k = (const PskKey*)SSL_get_app_data(ssl_);

	return k != nullptr ? k->dc : "";
}

std::string
Conn::peer_cert_subject() const
{
	if (ssl_ == nullptr) {
		return "";
	}

	X509* cert = SSL_get_peer_certificate(ssl_);

	if (cert == nullptr) {
		return "";
	}

	char buf[256];

	X509_NAME_oneline(X509_get_subject_name(cert), buf, sizeof(buf));
	X509_free(cert);

	return buf;
}

std::string
Conn::tls_version() const
{
	return ssl_ != nullptr ? SSL_get_version(ssl_) : "";
}

bool
Conn::enable_zstd_send(int level)
{
	if (cctx_ == nullptr && (cctx_ = ZSTD_createCCtx()) == nullptr) {
		return false;
	}

	ZSTD_CCtx_setParameter(cctx_, ZSTD_c_compressionLevel, level);
	// 8 MiB window - spans many batches; bounded memory per connection.
	ZSTD_CCtx_setParameter(cctx_, ZSTD_c_windowLog, 23);

	return true;
}

bool
Conn::enable_zstd_recv()
{
	if (dctx_ == nullptr && (dctx_ = ZSTD_createDCtx()) == nullptr) {
		return false;
	}

	ZSTD_DCtx_setParameter(dctx_, ZSTD_d_windowLogMax, 23);

	return true;
}

bool
Conn::write_all(const void* p, size_t n)
{
	if (ssl_ == nullptr) {
		return send_all(fd_, p, n);
	}

	const char* b = (const char*)p;

	while (n != 0) {
		int rv;
		int e;

		{
			std::lock_guard<std::mutex> g(ssl_lock_);

			ERR_clear_error();
			rv = SSL_write(ssl_, b, (int)std::min<size_t>(n, 1u << 30));
			e = rv > 0 ? SSL_ERROR_NONE : SSL_get_error(ssl_, rv);
		}

		if (rv > 0) {
			b += rv;
			n -= (size_t)rv;
			continue;
		}

		if ((e == SSL_ERROR_WANT_WRITE || e == SSL_ERROR_WANT_READ) &&
				wait_io(e == SSL_ERROR_WANT_WRITE)) {
			continue;
		}

		return false;
	}

	return true;
}

bool
Conn::read_all(void* p, size_t n)
{
	char* b = (char*)p;

	if (ssl_ == nullptr) {
		if (deadline_ms_.load() == 0) {
			return recv_all(fd_, p, n);
		}

		// Bounded in total, not only per read - a peer that has not said
		// who it is may not hold this thread by trickling bytes.
		while (n != 0) {
			if (! wait_io(false)) {
				return false;
			}

			ssize_t rv = recv(fd_, b, n, MSG_DONTWAIT);

			if (rv > 0) {
				b += rv;
				n -= (size_t)rv;
			}
			else if (rv == 0 || (errno != EINTR && errno != EAGAIN &&
					errno != EWOULDBLOCK)) {
				return false;
			}
		}

		return true;
	}

	while (n != 0) {
		int rv;
		int e;

		{
			std::lock_guard<std::mutex> g(ssl_lock_);

			ERR_clear_error();
			rv = SSL_read(ssl_, b, (int)std::min<size_t>(n, 1u << 30));
			e = rv > 0 ? SSL_ERROR_NONE : SSL_get_error(ssl_, rv);
		}

		if (rv > 0) {
			b += rv;
			n -= (size_t)rv;
			continue;
		}

		if ((e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) &&
				wait_io(e == SSL_ERROR_WANT_WRITE)) {
			continue;
		}

		return false; // closed, reset, timeout or TLS error
	}

	return true;
}

bool
Conn::send_frame(uint8_t type, const std::string& payload)
{
	const std::string* body = &payload;
	std::string z;

	if (payload.size() >= MAX_FRAME) {
		LOG_E("frame of %zu bytes is too large to send", payload.size());
		return false;
	}

	count(&ByteCounters::raw_out, payload.size() + 5);

	if (cctx_ != nullptr && payload.size() >= COMPRESS_MIN) {
		z.resize(ZSTD_compressBound(payload.size()) + 64);

		ZSTD_inBuffer in = { payload.data(), payload.size(), 0 };
		ZSTD_outBuffer out = { &z[0], z.size(), 0 };
		size_t rem;

		do {
			rem = ZSTD_compressStream2(cctx_, &out, &in, ZSTD_e_flush);

			if (ZSTD_isError(rem)) {
				LOG_E("zstd compress: %s", ZSTD_getErrorName(rem));
				return false;
			}

			if (rem != 0 && out.pos == out.size) {
				z.resize(z.size() * 2);
				out.dst = &z[0];
				out.size = z.size();
			}
		} while (rem != 0);

		z.resize(out.pos);
		body = &z;
		type |= FRAME_COMPRESSED;
	}

	if (body->size() >= MAX_FRAME) {
		LOG_E("frame of %zu bytes is too large to send", body->size());
		return false;
	}

	Writer w;

	w.u32le((uint32_t)body->size() + 1);
	w.u8(type);
	w.bytes(*body);

	count(&ByteCounters::wire_out, w.b.size());

	return write_all(w.b.data(), w.b.size());
}

bool
Conn::recv_frame(uint8_t& type, std::string& payload)
{
	uint8_t h[5];

	if (! read_all(h, 5)) {
		return false;
	}

	uint32_t len = (uint32_t)h[0] | ((uint32_t)h[1] << 8) |
			((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 24);

	if (len == 0 || len > max_frame_) {
		return false;
	}

	type = h[4];
	payload.clear();

	// Memory follows the bytes that really arrive, not the announced length.
	constexpr size_t CHUNK = 1u << 20;

	for (size_t need = len - 1; need != 0; ) {
		size_t n = std::min(need, CHUNK);
		size_t at = payload.size();

		payload.resize(at + n);

		if (! read_all(&payload[at], n)) {
			return false;
		}

		need -= n;
	}

	count(&ByteCounters::wire_in, len + 4);

	if ((type & FRAME_COMPRESSED) != 0) {
		if (dctx_ == nullptr) {
			LOG_E("compressed frame on an uncompressed connection");
			return false;
		}

		type &= (uint8_t)~FRAME_COMPRESSED;

		std::string out;
		size_t cap = std::min<size_t>(
				std::max<size_t>(payload.size() * 4, 64 * 1024), max_frame_);

		out.resize(cap);

		ZSTD_inBuffer in = { payload.data(), payload.size(), 0 };
		ZSTD_outBuffer ob = { &out[0], cap, 0 };

		while (true) {
			size_t rv = ZSTD_decompressStream(dctx_, &ob, &in);

			if (ZSTD_isError(rv)) {
				LOG_E("zstd decompress: %s", ZSTD_getErrorName(rv));
				return false;
			}

			if (in.pos == in.size && ob.pos < ob.size) {
				break; // frame fully decoded
			}

			if (ob.pos == ob.size) {
				if (cap >= max_frame_) {
					LOG_E("decompressed frame too large");
					return false;
				}

				cap = std::min<size_t>(cap * 2, max_frame_);
				out.resize(cap);
				ob.dst = &out[0];
				ob.size = cap;
			}
		}

		out.resize(ob.pos);
		payload = std::move(out);
	}

	count(&ByteCounters::raw_in, payload.size() + 5);

	return true;
}

} // namespace cexdr
