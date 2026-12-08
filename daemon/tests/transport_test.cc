// Transport unit test (make check - ASan/UBSan/LSan): PSK handshakes (incl.
// HelloRetryRequest), wrong key, frame limits, deadlines, zstd streams, a
// decompression bomb. Runs on socket pairs - no server needed.
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>

#include <sys/socket.h>
#include <unistd.h>

#include <openssl/ssl.h>

#include "config.h"
#include "transport.h"
#include "util.h"

using namespace cexdr;

static int n_fail = 0;
#define CHECK(c, what) do { if (c) { printf("  ok   %s\n", what); } else { printf("  FAIL %s\n", what); n_fail++; } } while (0)

static std::mt19937_64 rng(7);

static std::string rkey() { std::string k(32, '\0'); for (auto& c : k) c = (char)rng(); return k; }

static Config mkcfg(const std::string& dc, const std::string& peer, std::vector<std::string> keys) {
	Config c;
	c.dc_name = dc; c.ns = "test";
	PeerCfg p; p.name = peer; p.addrs.push_back(PeerAddr{ "x", 3100 });
	c.peers.push_back(p);
	c.peer_keys[peer] = std::move(keys);
	return c;
}

struct Pair {
	std::unique_ptr<Conn> c, s;
	Pair() {
		int fd[2];
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd) != 0) { perror("socketpair"); exit(2); }
		c.reset(new Conn(fd[0])); s.reset(new Conn(fd[1]));
		c->set_timeout_ms(3000); s->set_timeout_ms(3000);
	}
};

// returns client ok / server ok
static std::pair<bool, bool> shake(Pair& p, Tls& ct, const std::string& peer, Tls& st, std::string* cerr = nullptr, std::string* serr = nullptr) {
	bool sok = false; std::string se, ce;
	std::thread t([&] { sok = p.s->tls_accept(st.server(), se); if (! sok) p.s->shutdown(); });
	bool cok = p.c->tls_connect(ct.client(), ct.psk_for(peer), "", ce);
	if (! cok) p.c->shutdown();
	t.join();
	if (cerr) *cerr = ce;
	if (serr) *serr = se;
	return { cok, sok };
}

int main() {
	std::string k1 = rkey(), k2 = rkey(), k3 = rkey();
	std::string err;

	Config ca = mkcfg("dc1", "dc2", { k1 });        // dc1 connects with k1
	Config cb = mkcfg("dc2", "dc1", { k2, k1 });    // dc2 accepts k2 (new) and k1 (rotation)
	Config cx = mkcfg("dc1", "dc2", { k3 });        // wrong key
	Tls ta, tb, tx;

	if (! ta.init(ca, err) || ! tb.init(cb, err) || ! tx.init(cx, err)) { printf("init: %s\n", err.c_str()); return 2; }

	printf("psk handshake\n");
	{
		Pair p; std::string ce, se;
		auto r = shake(p, ta, "dc2", tb, &ce, &se);
		CHECK(r.first && r.second, "handshake with a rotation key");
		if (! r.first || ! r.second) printf("       client: %s / server: %s\n", ce.c_str(), se.c_str());
		CHECK(p.s->psk_dc() == "dc1", "server binds the key to dc1");
		CHECK(p.c->tls_version() == "TLSv1.3", "TLS 1.3");

		// frames both ways, compressed streams
		CHECK(p.c->enable_zstd(3) && p.s->enable_zstd(3), "zstd on");
		bool ok = true;
		std::thread echo([&] {
			for (int i = 0; i < 400; i++) {
				uint8_t t; std::string pl;
				if (! p.s->recv_frame(t, pl) || ! p.s->send_frame(t, pl)) { ok = false; return; }
			}
		});
		for (int i = 0; i < 400 && ok; i++) {
			size_t n = i % 7 == 0 ? rng() % 3000000 : rng() % 5000;
			std::string pl(n, 'a');
			if (i % 3 == 0) for (auto& c : pl) c = (char)rng();           // incompressible
			else for (size_t k = 0; k < n; k += 97) pl[k] = (char)rng();  // compressible
			uint8_t t = 0; std::string back;
			if (! p.c->send_frame((uint8_t)(1 + i % 10), pl) || ! p.c->recv_frame(t, back) || t != 1 + i % 10 || back != pl) ok = false;
		}
		echo.join();
		CHECK(ok, "400 frames echoed intact through TLS + zstd");
		printf("       raw %lu wire %lu\n", (unsigned long)p.c->own.raw_out.load(), (unsigned long)p.c->own.wire_out.load());
	}

	printf("wrong key\n");
	{
		Pair p; std::string ce, se;
		auto r = shake(p, tx, "dc2", tb, &ce, &se);
		CHECK(! r.first && ! r.second, "refused on both sides");
		printf("       client: %s / server: %s\n", ce.c_str(), se.c_str());
	}

	printf("HelloRetryRequest (server only takes P-384)\n");
	{
		Tls th; std::string e2;
		if (! th.init(cb, e2)) return 2;
		SSL_CTX_set1_groups_list(th.server(), "P-384");
		Pair p; std::string ce, se;
		auto r = shake(p, ta, "dc2", th, &ce, &se);
		CHECK(r.first && r.second, "psk handshake survives a HelloRetryRequest");
		if (! r.first || ! r.second) printf("       client: %s / server: %s\n", ce.c_str(), se.c_str());
		CHECK(p.s->psk_dc() == "dc1", "still authenticated by the key");
	}

	printf("many handshakes + failures (leak check)\n");
	{
		int okc = 0;
		for (int i = 0; i < 200; i++) {
			Pair p;
			auto r = shake(p, i % 4 == 3 ? tx : ta, "dc2", tb);
			okc += r.first && r.second;
		}
		CHECK(okc == 150, "150 of 200 succeed (every 4th uses a wrong key)");
	}

	printf("frame limit\n");
	{
		Pair p;
		p.s->set_max_frame(MAX_FRAME_UNAUTH);
		std::string big(1 << 20, 'x');
		bool sent = false;
		std::thread t([&] { sent = p.c->send_frame(1, big); });
		uint8_t ty; std::string pl;
		bool got = p.s->recv_frame(ty, pl);
		p.s->shutdown();
		t.join();
		CHECK(! got, "1 MiB frame refused before HELLO");
		CHECK(pl.capacity() < (64u << 10), "nothing allocated for it");
	}

	printf("announced length without bytes\n");
	{
		Pair p;
		p.s->set_timeout_ms(500);
		unsigned char h[5] = { 0xff, 0xff, 0xff, 0x1f, 0x01 }; // 512 MiB announced
		(void)! write(p.c->fd(), h, 5);
		uint8_t ty; std::string pl;
		uint64_t t0 = mono_ms();
		bool got = p.s->recv_frame(ty, pl);
		CHECK(! got && mono_ms() - t0 < 2000, "times out");
		CHECK(pl.capacity() <= (2u << 20), "allocated at most one chunk, not 512 MiB");
		printf("       capacity %zu\n", pl.capacity());
	}

	printf("deadlines\n");
	{
		Pair p; std::string se;
		p.s->set_timeout_ms(3000);
		p.s->set_deadline(mono_ms() + 400);
		// a client that trickles a byte every 100 ms keeps the idle timeout alive
		std::atomic<bool> stop{ false };
		std::thread t([&] { while (! stop.load()) { (void)! write(p.c->fd(), "\x16", 1); usleep(100000); } });
		uint64_t t0 = mono_ms();
		bool ok = p.s->tls_accept(tb.server(), se);
		uint64_t dt = mono_ms() - t0;
		stop = true; t.join();
		CHECK(! ok && dt < 1500, "TLS handshake cut at the deadline despite trickled bytes");
		printf("       %lu ms: %s\n", (unsigned long)dt, se.c_str());
	}
	{
		Pair p;
		p.s->set_timeout_ms(3000);
		p.s->set_deadline(mono_ms() + 400);
		std::atomic<bool> stop{ false };
		std::thread t([&] {
			unsigned char h[5] = { 100, 0, 0, 0, 1 };
			(void)! write(p.c->fd(), h, 5);
			while (! stop.load()) { (void)! write(p.c->fd(), "x", 1); usleep(100000); }
		});
		uint8_t ty; std::string pl;
		uint64_t t0 = mono_ms();
		bool ok = p.s->recv_frame(ty, pl);
		uint64_t dt = mono_ms() - t0;
		stop = true; t.join();
		CHECK(! ok && dt < 1500, "plaintext frame cut at the deadline despite trickled bytes");
		printf("       %lu ms\n", (unsigned long)dt);
	}

	printf("decompression bomb\n");
	{
		Pair p;
		CHECK(p.c->enable_zstd(3) && p.s->enable_zstd(3), "zstd on");
		p.s->set_max_frame(4u << 20);
		std::string zeros(64u << 20, '\0'); // compresses to a few KB
		bool sent = false;
		std::thread t([&] { sent = p.c->send_frame(3, zeros); });
		uint8_t ty; std::string pl;
		bool got = p.s->recv_frame(ty, pl);
		p.s->shutdown();
		t.join();
		CHECK(sent && ! got, "64 MiB of zeros refused by a 4 MiB limit");
		CHECK(pl.capacity() <= (8u << 20), "output buffer stayed within the limit");
	}

	printf(n_fail == 0 ? "ALL OK\n" : "%d FAILED\n", n_fail);
	return n_fail == 0 ? 0 : 1;
}
