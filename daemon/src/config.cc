#include "config.h"

#include <fstream>
#include <sstream>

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
		else if (key == "peer" && args.size() == 2) {
			PeerCfg p;
			p.name = args[0];

			if (! parse_host_port(args[1], p.host, p.port)) {
				return bad("expected <name> <host:port>");
			}

			cfg.peers.push_back(p);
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
		else if (key == "peer-timeout-ms" && num(n) && n >= 1000) {
			cfg.peer_timeout_ms = (int)n;
		}
		else if (key == "connect-timeout-ms" && num(n) && n >= 100) {
			cfg.connect_timeout_ms = (int)n;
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

	return true;
}

} // namespace cexdr
