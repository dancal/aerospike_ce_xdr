// Config parser unit test (make check - ASan/UBSan): defaults, every bound
// the parser enforces, names, key files and the rules between directives.
//   config_test [<file to load> ...]   - also load these files (they must parse)
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "util.h"

using namespace cexdr;

static int n_fail = 0;
static int n_ok = 0;
static std::string dir;

static void put(const std::string& name, const std::string& text) {
	std::ofstream out(dir + "/" + name);
	out << text;
}

static const char* BASE = "dc-name dc1\nnamespace test\npeer dc2 10.0.0.1:3100\n";

// Loads BASE + extra; the error must hold `want` ("" - must load).
static bool load(const std::string& extra, const std::string& want, Config* out = nullptr, const char* base = BASE) {
	put("c.conf", std::string(base) + extra);
	Config c;
	std::string err;
	bool ok = load_config(dir + "/c.conf", c, err);
	bool pass = want.empty() ? ok : (! ok && err.find(want) != std::string::npos);

	if (pass) {
		n_ok++;
	}
	else {
		n_fail++;
		printf("  FAIL [%s] want '%s' got %s '%s'\n", extra.c_str(), want.c_str(), ok ? "ok" : "error", err.c_str());
	}

	if (out) *out = c;
	return pass;
}

#define CHECK(c, what) do { if (c) { n_ok++; } else { printf("  FAIL %s\n", what); n_fail++; } } while (0)

int main(int argc, char** argv) {
	char tmpl[] = "/tmp/cexdr-config-test-XXXXXX";
	if (! mkdtemp(tmpl)) { perror("mkdtemp"); return 2; }
	dir = tmpl;
	log_set_level(Level::ERROR); // "world-readable key file" warnings are not the subject

	std::string key_a(64, 'a'), key_b(64, 'b');
	put("a.key", key_a + "\n");
	put("b.key", "# rotation key\n" + key_b.substr(0, 32) + "\n  " + key_b.substr(32) + "\n");
	put("short.key", "abcd\n");
	put("nothex.key", std::string(64, 'z') + "\n");
	for (const char* f : { "a.key", "b.key", "short.key", "nothex.key" }) chmod((dir + "/" + f).c_str(), 0600);
	std::string ka = dir + "/a.key", kb = dir + "/b.key";

	printf("defaults\n");
	{
		Config c;
		load("", "", &c);
		CHECK(c.dc_name == "dc1" && c.ns == "test", "names");
		CHECK(c.peers.size() == 1 && c.peers[0].name == "dc2" && c.peers[0].addrs.size() == 1 &&
				c.peers[0].addrs[0].host == "10.0.0.1" && c.peers[0].addrs[0].port == 3100, "peer");
		CHECK(c.as_host == "127.0.0.1" && c.as_port == 3000, "aerospike 127.0.0.1:3000");
		CHECK(c.listen_port == 3100 && c.admin_host == "127.0.0.1" && c.admin_port == 3101, "listen 3100, admin 127.0.0.1:3101");
		CHECK(c.metrics_port == 9146 && ! c.metrics_host.empty(), "metrics 9146");
		CHECK(c.batch_records == 500 && c.apply_threads == 32 && c.peer_streams == 2 && c.max_inflight_batches == 64, "batch / threads / streams");
		CHECK(c.compression && c.compression_level == 3 && c.delta_ship && c.apply_direct, "compression, delta, direct apply on");
		CHECK(c.peer_timeout_ms == 10000 && c.max_connections == 1024, "peer-timeout-ms 10000, max-connections 1024");
		CHECK(c.departed_safe_grace_ms == 60000 && c.departed_retain_ms == 3600000 && c.handoff_grace_ms == 30000, "departed / handoff grace");
		CHECK(! c.tls_on(), "no link security without keys or certificates");
	}

	printf("required directives and names\n");
	load("", "dc-name and namespace are required", nullptr, "namespace test\npeer dc2 h:1\n");
	load("", "dc-name and namespace are required", nullptr, "dc-name dc1\npeer dc2 h:1\n");
	load("", "at least one peer is required", nullptr, "dc-name dc1\nnamespace test\n");
	load("", "peer name equals dc-name", nullptr, "dc-name dc1\nnamespace test\npeer dc1 h:1\n");
	load("", "dc-name:", nullptr, "dc-name dc/1\nnamespace test\npeer dc2 h:1\n");
	load("", "dc-name:", nullptr, ("dc-name " + std::string(64, 'x') + "\nnamespace test\npeer dc2 h:1\n").c_str());
	load("", "", nullptr, ("dc-name " + std::string(63, 'x') + "\nnamespace test\npeer dc2 h:1\n").c_str());
	load("", "namespace:", nullptr, ("dc-name dc1\nnamespace " + std::string(32, 'n') + "\npeer dc2 h:1\n").c_str());
	load("", "namespace:", nullptr, "dc-name dc1\nnamespace te\"st\npeer dc2 h:1\n");
	load("", "a DC name is", nullptr, "dc-name dc1\nnamespace test\npeer d{c}2 h:1\n");

	printf("syntax\n");
	load("# a comment\n\n   \nlog-level debug # trailing comment\n", "");
	load("no-such-directive 1\n", "unknown or malformed directive");
	load("batch-records\n", "unknown or malformed directive");
	load("batch-records 10 20\n", "unknown or malformed directive");
	load("batch-records ten\n", "unknown or malformed directive");
	load("batch-records -5\n", "unknown or malformed directive");
	load("log-level loud\n", "expected debug|info|warning|error");
	load("aerospike localhost\n", "expected host:port");
	load("listen 0.0.0.0:notaport\n", "expected host:port");
	load("metrics-listen nowhere\n", "expected host:port or off");
	{
		Config c;
		load("metrics-listen off\n", "", &c);
		CHECK(c.metrics_host.empty(), "metrics-listen off");
		load("peer dc3 a:1,b:2 c:3\n", "", &c);
		CHECK(c.peers.size() == 2 && c.peers[1].addrs.size() == 3 && c.peers[1].addrs[2].host == "c" && c.peers[1].addrs[2].port == 3, "peer address lists");
	}
	load("peer dc3 ,\n", "peer needs at least one address");
	load("peer dc3 hostonly\n", "expected <name> <host:port>");

	printf("bounds\n");
	struct { const char* key; const char* lo_bad; const char* lo_ok; const char* hi_ok; const char* hi_bad; } B[] = {
		{ "batch-records", "0", "1", "2000", "2001" },
		{ "apply-threads", "0", "1", "512", "513" },
		{ "scan-pids-per-request", "0", "1", "4096", "4097" },
		{ "peer-timeout-ms", "999", "1000", "3600000", "3600001" },
		{ "connect-timeout-ms", "99", "100", "600000", "600001" },
		{ "max-connections", "7", "8", "65536", "65537" },
		{ "max-inflight-batches", "0", "1", "1024", "1025" },
		{ "compression-level", "0", "1", "19", "20" },
		{ "peer-streams", "0", "1", "64", "65" },
		{ "tcp-buffer-bytes", nullptr, "0", "1073741824", "1073741825" },
		{ "reconnect-max-backoff-ms", "99", "100", "60000", nullptr },
		{ "pull-max", "0", "1", "1000000", nullptr },
		{ "heartbeat-ms", "0", "1", "60000", nullptr },
		{ "checkpoint-ms", "0", "1", "60000", nullptr },
		{ "safe-lut-period-ms", "0", "1", "60000", nullptr },
		{ "stats-log-ms", "0", "1", "600000", nullptr },
	};
	for (const auto& b : B) {
		std::string k = std::string(b.key) + " ";
		if (b.lo_bad) load(k + b.lo_bad + "\n", "unknown or malformed directive");
		load(k + b.lo_ok + "\n", "");
		load(k + b.hi_ok + "\n", "");
		if (b.hi_bad) load(k + b.hi_bad + "\n", "unknown or malformed directive");
	}
	for (const char* k : { "handoff-grace-ms", "departed-safe-grace-ms", "departed-retain-ms", "lst-margin-ms",
			"pull-interval-ms", "lag-alarm-ms", "scan-catchup-min-backlog" }) {
		load(std::string(k) + " 0\n", "");
		load(std::string(k) + " 86400000\n", "");
		load(std::string(k) + " 1x\n", "unknown or malformed directive");
	}
	load("compression zstd\n", "");
	load("compression off\n", "");
	load("compression gzip\n", "unknown or malformed directive");
	load("tcp-congestion default\n", "");
	for (const char* k : { "ship-local-bins-only", "delta-ship", "apply-direct" }) {
		load(std::string(k) + " true\n", "");
		load(std::string(k) + " false\n", "");
		load(std::string(k) + " maybe\n", "unknown or malformed directive");
	}
	{
		Config c;
		load("batch-records 250\npeer-streams 8\ncompression off\ndelta-ship false\napply-direct false\n"
				"departed-safe-grace-ms 600000\ntcp-congestion bbr\nadmin-listen 127.0.0.1:4101\n", "", &c);
		CHECK(c.batch_records == 250 && c.peer_streams == 8 && ! c.compression && ! c.delta_ship && ! c.apply_direct &&
				c.departed_safe_grace_ms == 600000 && c.tcp_congestion == "bbr" && c.admin_port == 4101, "values are taken");
	}

	printf("link security\n");
	{
		Config c;
		load("peer-key dc2 " + ka + "\n", "", &c);
		CHECK(c.tls_on() && c.keys_for("dc2") && c.keys_for("dc2")->size() == 1 &&
				(*c.keys_for("dc2"))[0] == std::string(32, '\xaa'), "32-byte key from 64 hex digits");
		load("peer-key dc2 " + ka + " " + kb + "\n", "", &c);
		CHECK(c.keys_for("dc2")->size() == 2 && (*c.keys_for("dc2"))[1] == std::string(32, '\xbb'), "rotation: two keys, comments and whitespace in the file");
	}
	load("peer-key dc2 " + dir + "/missing.key\n", "cannot read key file");
	load("peer-key dc2 " + dir + "/short.key\n", "must hold 64 hex digits");
	load("peer-key dc2 " + dir + "/nothex.key\n", "is not hex");
	load("peer-key dc9 " + ka + "\n", "which is not a peer");
	load("peer dc3 h:1\npeer-key dc2 " + ka + "\n", "peer dc3 has no peer-key");
	load("peer dc3 h:1\npeer-key dc2 " + ka + "\npeer-key dc3 " + ka + "\n", "have the same peer-key");
	load("peer dc3 h:1\npeer-key dc2 " + ka + "\npeer-key dc3 " + kb + "\n", "");
	load("tls-cert " + ka + "\n", "tls-cert, tls-key and tls-ca go together");
	load("tls-cert " + ka + "\ntls-key " + ka + "\ntls-ca " + dir + "/missing.crt\n", "cannot read");
	load("tls-cert " + ka + "\ntls-key " + ka + "\ntls-ca " + ka + "\ntls-min-version 1.2\ntls-name dc2 dc2.example.com\n", "");
	load("tls-min-version 1.1\n", "tls-min-version");
	load("peer-allow 10.0.0.0/8 192.168.1.7 fd00::/8\n", "");
	load("peer-allow 10.0.0.0/33\n", "peer-allow");
	load("peer-allow example.com\n", "peer-allow");
	load("admin-listen 0.0.0.0:3100\n", "admin-listen must differ from listen");
	load("admin-listen off\n", "");

	// Config files given on the command line (the samples and the test
	// beds' files) must load with this build.
	for (int i = 1; i < argc; i++) {
		Config c;
		std::string err;
		bool ok = load_config(argv[i], c, err);
		printf("%s %s%s%s\n", ok ? "  ok  " : "  FAIL", argv[i], ok ? "" : ": ", err.c_str());
		ok ? n_ok++ : n_fail++;
	}

	std::string rm = "rm -rf '" + dir + "'";
	if (system(rm.c_str()) != 0) { /* leftover temp dir - not a test result */ }

	printf(n_fail == 0 ? "ALL OK (%d checks)\n" : "%d FAILED (of %d)\n", n_fail == 0 ? n_ok : n_fail, n_ok + n_fail);
	return n_fail == 0 ? 0 : 1;
}
