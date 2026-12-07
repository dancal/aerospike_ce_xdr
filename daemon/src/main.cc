// aerospike-ce-xdr - CE XDR daemon entry point.
//
//   aerospike-ce-xdr --config <file>                 run the daemon
//   aerospike-ce-xdr --stats <host:port>             print a daemon's stats (JSON)
//   aerospike-ce-xdr --pause <host:port> on|off      stop / resume a daemon's shipping
//   aerospike-ce-xdr --version                       print the version

#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>

#include "config.h"
#include "daemon.h"
#include "peer.h"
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

	uint8_t rtype = 0;
	std::string resp;

	if (! send_frame(fd, type, payload) || ! recv_frame(fd, rtype, resp)) {
		fprintf(stderr, "request failed\n");
		close_fd(fd);
		return 1;
	}

	close_fd(fd);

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
			"       aerospike-ce-xdr --stats <host:port>\n"
			"       aerospike-ce-xdr --pause <host:port> on|off\n"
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

	if (argc == 3 && strcmp(argv[1], "--stats") == 0) {
		return admin(argv[2], F_STATS, "");
	}

	if (argc == 4 && strcmp(argv[1], "--pause") == 0) {
		std::string p(1, strcmp(argv[3], "on") == 0 ? '\1' : '\0');
		return admin(argv[2], F_PAUSE, p);
	}

	if (argc != 3 || (strcmp(argv[1], "--config") != 0 && strcmp(argv[1], "-c") != 0)) {
		usage();
		return 2;
	}

	Config cfg;
	std::string err;

	if (! load_config(argv[2], cfg, err)) {
		fprintf(stderr, "config error: %s\n", err.c_str());
		return 2;
	}

	log_set_level(cfg.log_level);

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, nullptr);
	sigaction(SIGINT, &sa, nullptr);
	signal(SIGPIPE, SIG_IGN);

	Daemon d(cfg);

	return d.run();
}
