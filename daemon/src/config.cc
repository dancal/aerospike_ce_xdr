#include "config.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cexdr {

static bool
to_u64(const std::string& v, uint64_t& out)
{
	char* end = nullptr;
	unsigned long long x = strtoull(v.c_str(), &end, 10);

	if (v.empty() || *end != '\0') {
		return false;
	}

	out = x;
	return true;
}

// Key file: 64 hex digits (32 bytes), whitespace ignored, '#' comments.
static bool
read_key_file(const std::string& path, std::string& key, std::string& err)
{
	std::ifstream in(path);

	if (! in) {
		err = "cannot read key file " + path;
		return false;
	}

	std::string hexs;
	std::string line;

	while (std::getline(in, line)) {
		size_t h = line.find('#');

		if (h != std::string::npos) {
			line.resize(h);
		}

		for (char c : line) {
			if (! isspace((unsigned char)c)) {
				hexs += c;
			}
		}
	}

	if (hexs.size() != 64) {
		err = "key file " + path + " must hold 64 hex digits (32 bytes - aerospike-ce-xdr --gen-key)";
		return false;
	}

	key.clear();

	for (size_t i = 0; i < hexs.size(); i += 2) {
		char* end = nullptr;
		std::string b = hexs.substr(i, 2);
		long v = strtol(b.c_str(), &end, 16);

		if (*end != '\0') {
			err = "key file " + path + " is not hex";
			return false;
		}

		key.push_back((char)v);
	}

	struct stat st;

	if (stat(path.c_str(), &st) == 0 && (st.st_mode & S_IROTH) != 0) {
		LOG_W("key file %s is world-readable - chmod 640", path.c_str());
	}

	return true;
}

static bool
parse_cidr(const std::string& v, Config::Cidr& c)
{
	std::string a = v;
	int bits = -1;
	size_t slash = v.find('/');

	if (slash != std::string::npos) {
		a = v.substr(0, slash);

		uint64_t b = 0;

		if (! to_u64(v.substr(slash + 1), b) || b > 128) {
			return false;
		}

		bits = (int)b;
	}

	if (inet_pton(AF_INET, a.c_str(), c.addr) == 1) {
		c.fam = 4;
		c.bits = bits < 0 ? 32 : bits;
		return c.bits <= 32;
	}

	if (inet_pton(AF_INET6, a.c_str(), c.addr) == 1) {
		c.fam = 6;
		c.bits = bits < 0 ? 128 : bits;
		return c.bits <= 128;
	}

	return false;
}

static bool
prefix_match(const uint8_t* a, const uint8_t* b, int bits)
{
	int full = bits / 8;

	for (int i = 0; i < full; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}

	int rem = bits % 8;

	if (rem == 0) {
		return true;
	}

	uint8_t mask = (uint8_t)(0xff << (8 - rem));

	return (a[full] & mask) == (b[full] & mask);
}

bool
Config::allowed(const sockaddr* sa) const
{
	if (peer_allow.empty()) {
		return true;
	}

	uint8_t a[16];
	uint8_t fam;

	if (sa->sa_family == AF_INET) {
		memcpy(a, &((const sockaddr_in*)sa)->sin_addr, 4);
		fam = 4;
	}
	else if (sa->sa_family == AF_INET6) {
		const in6_addr& a6 = ((const sockaddr_in6*)sa)->sin6_addr;

		if (IN6_IS_ADDR_V4MAPPED(&a6)) {
			memcpy(a, a6.s6_addr + 12, 4);
			fam = 4;
		}
		else {
			memcpy(a, a6.s6_addr, 16);
			fam = 6;
		}
	}
	else {
		return false;
	}

	for (const auto& c : peer_allow) {
		if (c.fam == fam && prefix_match(a, c.addr, c.bits)) {
			return true;
		}
	}

	return false;
}

bool
load_config(const std::string& path, Config& cfg, std::string& err)
{
	std::ifstream in(path);

	if (! in) {
		err = "cannot open " + path;
		return false;
	}

	std::string line;
	int line_no = 0;

	while (std::getline(in, line)) {
		line_no++;

		size_t hash = line.find('#');

		if (hash != std::string::npos) {
			line.resize(hash);
		}

		std::istringstream ss(line);
		std::string key;

		if (! (ss >> key)) {
			continue;
		}

		std::vector<std::string> args;
		std::string a;

		while (ss >> a) {
			args.push_back(a);
		}

		auto bad = [&](const char* why) {
			err = path + ":" + std::to_string(line_no) + ": " + key + " - " + why;
			return false;
		};

		auto num = [&](uint64_t& out) {
			return args.size() == 1 && to_u64(args[0], out);
		};

		uint64_t n = 0;

		if (key == "dc-name" && args.size() == 1) {
			cfg.dc_name = args[0];
		}
		else if (key == "namespace" && args.size() == 1) {
			cfg.ns = args[0];
		}
		else if (key == "aerospike" && args.size() == 1) {
			if (! parse_host_port(args[0], cfg.as_host, cfg.as_port)) {
				return bad("expected host:port");
			}
		}
		else if (key == "listen" && args.size() == 1) {
			if (! parse_host_port(args[0], cfg.listen_host, cfg.listen_port)) {
				return bad("expected host:port");
			}
		}
		else if (key == "peer" && args.size() >= 2) {
			// peer <dc> <host:port>[,<host:port>...] [<host:port> ...]
			PeerCfg p;
			p.name = args[0];

			for (size_t i = 1; i < args.size(); i++) {
				std::string list = args[i];
				size_t at = 0;

				while (at <= list.size()) {
					size_t comma = list.find(',', at);
					std::string one = list.substr(at, comma == std::string::npos ?
							std::string::npos : comma - at);

					if (! one.empty()) {
						PeerAddr a;

						if (! parse_host_port(one, a.host, a.port)) {
							return bad("expected <name> <host:port>[,<host:port>...]");
						}

						p.addrs.push_back(a);
					}

					if (comma == std::string::npos) {
						break;
					}

					at = comma + 1;
				}
			}

			if (p.addrs.empty()) {
				return bad("peer needs at least one address");
			}

			cfg.peers.push_back(p);
		}
		else if (key == "metrics-listen" && args.size() == 1) {
			if (args[0] == "off") {
				cfg.metrics_host.clear();
			}
			else if (! parse_host_port(args[0], cfg.metrics_host, cfg.metrics_port)) {
				return bad("expected host:port or off");
			}
		}
		else if (key == "handoff-grace-ms" && num(n)) {
			cfg.handoff_grace_ms = n;
		}
		else if (key == "departed-safe-grace-ms" && num(n)) {
			cfg.departed_safe_grace_ms = n;
		}
		else if (key == "departed-retain-ms" && num(n)) {
			cfg.departed_retain_ms = n;
		}
		else if (key == "lst-margin-ms" && num(n)) {
			cfg.lst_margin_ms = n;
		}
		else if (key == "pull-interval-ms" && num(n)) {
			cfg.pull_interval_ms = n;
		}
		else if (key == "pull-max" && num(n) && n > 0) {
			cfg.pull_max = (uint32_t)n;
		}
		else if (key == "batch-records" && num(n) && n > 0 && n <= 2000) {
			cfg.batch_records = (uint32_t)n;
		}
		else if (key == "apply-threads" && num(n) && n > 0 && n <= 512) {
			cfg.apply_threads = (uint32_t)n;
		}
		else if (key == "heartbeat-ms" && num(n) && n > 0) {
			cfg.heartbeat_ms = n;
		}
		else if (key == "checkpoint-ms" && num(n) && n > 0) {
			cfg.checkpoint_ms = n;
		}
		else if (key == "safe-lut-period-ms" && num(n) && n > 0) {
			cfg.safe_lut_period_ms = n;
		}
		else if (key == "lag-alarm-ms" && num(n)) {
			cfg.lag_alarm_ms = n;
		}
		else if (key == "stats-log-ms" && num(n) && n > 0) {
			cfg.stats_log_ms = n;
		}
		else if (key == "scan-pids-per-request" && num(n) && n > 0 && n <= 4096) {
			cfg.scan_pids_per_req = (uint32_t)n;
		}
		else if (key == "peer-timeout-ms" && num(n) && n >= 1000 && n <= 3600000) {
			cfg.peer_timeout_ms = (int)n;
		}
		else if (key == "connect-timeout-ms" && num(n) && n >= 100 && n <= 600000) {
			cfg.connect_timeout_ms = (int)n;
		}
		else if (key == "max-connections" && num(n) && n >= 8 && n <= 65536) {
			cfg.max_connections = (uint32_t)n;
		}
		else if (key == "reconnect-max-backoff-ms" && num(n) && n >= 100) {
			cfg.reconnect_max_backoff_ms = n;
		}
		else if (key == "ship-local-bins-only" && args.size() == 1 &&
				(args[0] == "true" || args[0] == "false")) {
			cfg.ship_local_bins_only = args[0] == "true";
		}
		else if (key == "scan-catchup-min-backlog" && num(n)) {
			cfg.scan_catchup_min_backlog = n;
		}
		else if (key == "max-inflight-batches" && num(n) && n >= 1 && n <= 1024) {
			cfg.max_inflight_batches = (uint32_t)n;
		}
		else if (key == "peer-key" && args.size() >= 2) {
			// peer-key <dc> <key-file> [<key-file> ...]
			auto& keys = cfg.peer_keys[args[0]];

			for (size_t i = 1; i < args.size(); i++) {
				std::string k;
				std::string why;

				if (! read_key_file(args[i], k, why)) {
					return bad(why.c_str());
				}

				keys.push_back(k);
			}
		}
		else if (key == "tls-cert" && args.size() == 1) {
			cfg.tls_cert = args[0];
		}
		else if (key == "tls-key" && args.size() == 1) {
			cfg.tls_key = args[0];
		}
		else if (key == "tls-ca" && args.size() == 1) {
			cfg.tls_ca = args[0];
		}
		else if (key == "tls-min-version" && args.size() == 1) {
			if (args[0] != "1.2" && args[0] != "1.3") {
				return bad("expected 1.2 or 1.3");
			}

			cfg.tls_min_version = args[0];
		}
		else if (key == "tls-name" && args.size() == 2) {
			// tls-name <dc> <name in that DC's certificate>
			cfg.tls_names[args[0]] = args[1];
		}
		else if (key == "peer-allow" && ! args.empty()) {
			// peer-allow <cidr>[,<cidr>...] [<cidr> ...]
			for (const auto& list : args) {
				size_t at = 0;

				while (at <= list.size()) {
					size_t comma = list.find(',', at);
					std::string one = list.substr(at, comma == std::string::npos ?
							std::string::npos : comma - at);

					if (! one.empty()) {
						Config::Cidr c;

						if (! parse_cidr(one, c)) {
							return bad("expected <addr>[/<bits>]");
						}

						cfg.peer_allow.push_back(c);
					}

					if (comma == std::string::npos) {
						break;
					}

					at = comma + 1;
				}
			}
		}
		else if (key == "admin-listen" && args.size() == 1) {
			if (args[0] == "off") {
				cfg.admin_host.clear();
			}
			else if (! parse_host_port(args[0], cfg.admin_host, cfg.admin_port)) {
				return bad("expected host:port or off");
			}
		}
		else if (key == "compression" && args.size() == 1 &&
				(args[0] == "zstd" || args[0] == "off")) {
			cfg.compression = args[0] == "zstd";
		}
		else if (key == "compression-level" && num(n) && n >= 1 && n <= 19) {
			cfg.compression_level = (int)n;
		}
		else if (key == "peer-streams" && num(n) && n >= 1 && n <= 64) {
			cfg.peer_streams = (uint32_t)n;
		}
		else if (key == "tcp-buffer-bytes" && num(n) && n <= (1u << 30)) {
			cfg.tcp_buffer_bytes = (int)n;
		}
		else if (key == "tcp-congestion" && args.size() == 1) {
			cfg.tcp_congestion = args[0] == "default" ? "" : args[0];
		}
		else if (key == "delta-ship" && args.size() == 1 &&
				(args[0] == "true" || args[0] == "false")) {
			cfg.delta_ship = args[0] == "true";
		}
		else if (key == "apply-direct" && args.size() == 1 &&
				(args[0] == "true" || args[0] == "false")) {
			cfg.apply_direct = args[0] == "true";
		}
		else if (key == "log-level" && args.size() == 1) {
			const std::string& v = args[0];

			if (v == "debug") { cfg.log_level = Level::DEBUG; }
			else if (v == "info") { cfg.log_level = Level::INFO; }
			else if (v == "warning") { cfg.log_level = Level::WARN; }
			else if (v == "error") { cfg.log_level = Level::ERROR; }
			else { return bad("expected debug|info|warning|error"); }
		}
		else {
			return bad("unknown or malformed directive");
		}
	}

	if (cfg.dc_name.empty() || cfg.ns.empty()) {
		err = "dc-name and namespace are required";
		return false;
	}

	// Names go into logs, the stats JSON, metric labels and the names of the
	// shared _ce_xdr records as they are.
	auto name_ok = [](const std::string& s, size_t max) {
		if (s.empty() || s.size() > max) {
			return false;
		}

		for (char c : s) {
			if (! ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
					(c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) {
				return false;
			}
		}

		return true;
	};

	if (! name_ok(cfg.dc_name, 63)) {
		err = "dc-name: up to 63 letters, digits, '_', '-' and '.'";
		return false;
	}

	if (! name_ok(cfg.ns, 31)) {
		err = "namespace: up to 31 letters, digits, '_', '-' and '.'";
		return false;
	}

	for (const auto& p : cfg.peers) {
		if (! name_ok(p.name, 63)) {
			err = "peer " + p.name + ": a DC name is up to 63 letters, digits, '_', '-' and '.'";
			return false;
		}
	}

	if (cfg.peers.empty()) {
		err = "at least one peer is required";
		return false;
	}

	for (const auto& p : cfg.peers) {
		if (p.name == cfg.dc_name) {
			err = "peer name equals dc-name";
			return false;
		}
	}

	int tls_set = (cfg.tls_cert.empty() ? 0 : 1) + (cfg.tls_key.empty() ? 0 : 1) +
			(cfg.tls_ca.empty() ? 0 : 1);

	if (tls_set != 0 && tls_set != 3) {
		err = "tls-cert, tls-key and tls-ca go together";
		return false;
	}

	if (tls_set == 3) {
		for (const std::string* f : { &cfg.tls_cert, &cfg.tls_key, &cfg.tls_ca }) {
			if (access(f->c_str(), R_OK) != 0) {
				err = "cannot read " + *f;
				return false;
			}
		}
	}

	for (const auto& kv : cfg.peer_keys) {
		bool known = false;

		for (const auto& p : cfg.peers) {
			known |= p.name == kv.first;
		}

		if (! known) {
			err = "peer-key for " + kv.first + ", which is not a peer";
			return false;
		}
	}

	// A key identifies one DC pair: shared by two peers, either could pass
	// as the other.
	for (auto a = cfg.peer_keys.begin(); a != cfg.peer_keys.end(); ++a) {
		for (auto b = std::next(a); b != cfg.peer_keys.end(); ++b) {
			for (const auto& k : a->second) {
				if (std::find(b->second.begin(), b->second.end(), k) != b->second.end()) {
					err = "peers " + a->first + " and " + b->first +
							" have the same peer-key - every DC pair needs its own";
					return false;
				}
			}
		}
	}

	// Encrypted links are all-or-nothing: every peer needs a key or a
	// certificate once either is configured.
	if (cfg.tls_on() && cfg.tls_cert.empty()) {
		for (const auto& p : cfg.peers) {
			if (cfg.keys_for(p.name) == nullptr) {
				err = "peer " + p.name + " has no peer-key (and no tls-cert is configured)";
				return false;
			}
		}
	}

	if (! cfg.admin_host.empty() && cfg.admin_port == cfg.listen_port &&
			(cfg.admin_host == cfg.listen_host || cfg.listen_host == "0.0.0.0")) {
		err = "admin-listen must differ from listen";
		return false;
	}

	return true;
}

} // namespace cexdr
