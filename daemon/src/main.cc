// aerospike-ce-xdr - CE XDR daemon entry point.
//
//   aerospike-ce-xdr --config <file>                 run the daemon
//   aerospike-ce-xdr --check-config <file>           load the configuration (key files,
//                                                    certificates) and exit - 0 if it is valid
//   aerospike-ce-xdr --stats <host:port>             print a daemon's stats (JSON)
//                                                    (its admin-listen, default 127.0.0.1:3101)
//   aerospike-ce-xdr --pause <host:port> on|off      stop / resume a daemon's shipping
//   aerospike-ce-xdr --gen-key                       print a new peer-key (64 hex digits)
//   aerospike-ce-xdr --version                       print the version

#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <openssl/rand.h>

#include "config.h"
#include "daemon.h"
#include "peer.h"
#include "transport.h"
#include "util.h"
#include "version.h"

using namespace cexdr;

static void
on_signal(int sig)
{
	(void)sig;
	g_stop = true;
}

static int
admin(const std::string& addr, uint8_t type, const std::string& payload)
{
	std::string host;
	int port = 0;

	if (! parse_host_port(addr, host, port)) {
		fprintf(stderr, "bad address %s\n", addr.c_str());
		return 2;
	}

	int fd = tcp_connect(host, port, 5000);

	if (fd < 0) {
		fprintf(stderr, "cannot connect to %s\n", addr.c_str());
		return 1;
	}

	Conn c(fd);
	uint8_t rtype = 0;
	std::string resp;

	c.set_timeout_ms(10000);

	if (! c.send_frame(type, payload) || ! c.recv_frame(rtype, resp)) {
		fprintf(stderr, "request failed\n");
		return 1;
	}

	if (rtype == F_STATS_REPLY) {
		Reader r(resp);
		printf("%s\n", r.str32().c_str());
	}
	else {
		printf("ok\n");
	}

	return 0;
}

static void
usage()
{
	fprintf(stderr,
			"usage: aerospike-ce-xdr --config <file>\n"
			"       aerospike-ce-xdr --check-config <file>\n"
			"       aerospike-ce-xdr --stats <host:port>\n"
			"       aerospike-ce-xdr --pause <host:port> on|off\n"
			"       aerospike-ce-xdr --gen-key > /etc/aerospike-ce-xdr/<dc1>-<dc2>.key\n"
			"       aerospike-ce-xdr --version\n");
}

int
main(int argc, char** argv)
{
	if (argc == 2 && (strcmp(argv[1], "--version") == 0 ||
			strcmp(argv[1], "-V") == 0)) {
		printf("aerospike-ce-xdr %s\n", CE_XDR_VERSION);
		return 0;
	}

	if (argc == 2 && strcmp(argv[1], "--gen-key") == 0) {
		// One key per DC pair - copy the same file to both DCs (chmod 640).
		unsigned char k[32];

		if (RAND_bytes(k, sizeof(k)) != 1) {
			fprintf(stderr, "no randomness\n");
			return 1;
		}

		printf("%s\n", hex(k, sizeof(k)).c_str());
		return 0;
	}

	if (argc == 3 && strcmp(argv[1], "--stats") == 0) {
		return admin(argv[2], F_STATS, "");
	}

	if (argc == 4 && strcmp(argv[1], "--pause") == 0) {
		std::string p(1, strcmp(argv[3], "on") == 0 ? '\1' : '\0');
		return admin(argv[2], F_PAUSE, p);
	}

	bool check_only = argc == 3 && strcmp(argv[1], "--check-config") == 0;

	if (! check_only && (argc != 3 ||
			(strcmp(argv[1], "--config") != 0 && strcmp(argv[1], "-c") != 0))) {
		usage();
		return 2;
	}

	Config cfg;
	std::string err;

	if (! load_config(argv[2], cfg, err)) {
		fprintf(stderr, "config error: %s\n", err.c_str());
		return 2;
	}

	if (check_only) {
		// Everything the daemon reads before it connects anywhere: the file,
		// the key files, the certificates (does the key match the chain?).
		Tls tls;

		if (! tls.init(cfg, err)) {
			fprintf(stderr, "config error: TLS setup failed: %s\n", err.c_str());
			return 2;
		}

		printf("%s: ok (dc-name %s, namespace %s, %zu peer%s, link %s)\n", argv[2],
				cfg.dc_name.c_str(), cfg.ns.c_str(), cfg.peers.size(),
				cfg.peers.size() == 1 ? "" : "s",
				! cfg.tls_on() ? "not encrypted" :
						cfg.peer_keys.empty() ? "certificates" :
								cfg.tls_cert.empty() ? "pre-shared key" :
										"pre-shared key + certificates");
		return 0;
	}

	log_set_level(cfg.log_level);

#ifdef __GLIBC__
	// Fixed allocator thresholds (glibc's defaults). Left alone, glibc raises
	// them to the size of the first large buffer freed (up to 32 / 64 MiB) -
	// from then on every thread's arena keeps that much free memory to
	// itself, so a burst of large records would stay in the resident size
	// for good. Fixed, large buffers come from and go back to the system.
	mallopt(M_MMAP_THRESHOLD, 128 * 1024);
	mallopt(M_TRIM_THRESHOLD, 128 * 1024);
#endif

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, nullptr);
	sigaction(SIGINT, &sa, nullptr);
	signal(SIGPIPE, SIG_IGN);

	Daemon d(cfg);

	if (! d.init(err)) {
		fprintf(stderr, "TLS setup failed: %s\n", err.c_str());
		return 2;
	}

	return d.run();
}
