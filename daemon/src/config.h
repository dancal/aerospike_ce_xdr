// aerospike-ce-xdr - configuration (simple "key value" lines, '#' comments).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "util.h"

namespace cexdr {

struct PeerCfg {
	std::string name; // remote DC name
	std::string host; // remote aerospike-ce-xdr address
	int port = 3100;
};

struct Config {
	std::string dc_name;
	std::string ns;
	std::string as_host = "127.0.0.1"; // local node - must be loopback
	int as_port = 3000;
	std::string listen_host = "0.0.0.0";
	int listen_port = 3100;
	std::vector<PeerCfg> peers;

	uint64_t lst_margin_ms = 2000; // in-flight writes not yet in the ring
	uint64_t pull_interval_ms = 20;
	uint32_t pull_max = 20000;
	uint32_t batch_records = 500;
	uint32_t apply_threads = 32;          // shared apply pool (local connections)
	uint64_t heartbeat_ms = 1000;
	uint64_t checkpoint_ms = 1000;
	uint64_t safe_lut_period_ms = 1000;
	uint64_t lag_alarm_ms = 60000;
	uint64_t stats_log_ms = 10000;
	uint32_t scan_pids_per_req = 64;
	bool ship_local_bins_only = false;  // true - only bins this DC originated
	uint32_t max_inflight_batches = 16; // pipelined, unacknowledged batches
	uint64_t scan_catchup_min_backlog = 200000; // 0 - never switch to scan
	int peer_timeout_ms = 10000;        // send/recv on an established link
	int connect_timeout_ms = 3000;
	uint64_t reconnect_max_backoff_ms = 1000;
	Level log_level = Level::INFO;
};

bool load_config(const std::string& path, Config& cfg, std::string& err);

} // namespace cexdr
