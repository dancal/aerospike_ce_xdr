// aerospike-ce-xdr - configuration (simple "key value" lines, '#' comments).
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <sys/socket.h>

#include "util.h"

namespace cexdr {

struct PeerAddr {
	std::string host;
	int port = 3100;
};

struct PeerCfg {
	std::string name;            // remote DC name
	std::vector<PeerAddr> addrs; // remote aerospike-ce-xdr daemons (any of them)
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
	uint32_t max_inflight_batches = 64; // pipelined, unacknowledged batches (per peer)
	uint64_t scan_catchup_min_backlog = 200000; // 0 - never switch to scan
	int peer_timeout_ms = 10000;        // send/recv on an established link
	uint32_t max_connections = 1024;    // inbound (peer + admin) at a time
	int connect_timeout_ms = 3000;
	uint64_t reconnect_max_backoff_ms = 1000;
	Level log_level = Level::INFO;

	// Prometheus text exposition on http://<metrics-listen>/metrics (empty - off).
	std::string metrics_host = "0.0.0.0";
	int metrics_port = 9146;

	// Cluster: a node that stopped mastering a partition keeps its published
	// LST below records it could no longer ship for this long, so the new
	// master's recovery point covers them.
	uint64_t handoff_grace_ms = 30000;
	// A departed node's LST still bounds the safe point for this long (new
	// masters pick up its partitions and hold their own LST meanwhile) ...
	uint64_t departed_safe_grace_ms = 60000;
	// ... and still bounds recovery points (and is kept) for this long.
	uint64_t departed_retain_ms = 3600000;

	// --- peer link (WAN / trans-oceanic) ---
	// Pre-shared keys (TLS 1.3 PSK + ECDHE, no certificates): per remote DC
	// the keys of that DC pair (32 bytes each, from key files). The first is
	// used to connect; all are accepted (rotation).
	std::map<std::string, std::vector<std::string>> peer_keys;
	// Certificates (mutual TLS) - for peers without a peer-key.
	std::string tls_cert;            // PEM chain of this daemon
	std::string tls_key;             // PEM private key
	std::string tls_ca;              // PEM CA bundle peers' certificates must chain to
	std::string tls_min_version = "1.3"; // 1.2 | 1.3
	// Expected certificate name (DNS SAN / CN) per remote DC; default: the DC name.
	std::map<std::string, std::string> tls_names;
	// Inbound connections only from these networks (empty - any).
	struct Cidr { uint8_t fam = 4; uint8_t addr[16] = {}; int bits = 0; };
	std::vector<Cidr> peer_allow;
	// STATS / PAUSE control port (empty host - off). Without TLS the peer port
	// also answers them (backward compatible); with TLS only this port does.
	std::string admin_host = "127.0.0.1";
	int admin_port = 3101;
	bool compression = true;       // zstd on the peer link (if both ends support it)
	int compression_level = 3;
	uint32_t peer_streams = 2;     // parallel connections per peer (4-8 across oceans)
	int tcp_buffer_bytes = 0;      // SO_SNDBUF / SO_RCVBUF (0 - autotuning)
	std::string tcp_congestion;    // e.g. bbr ("" - system default)
	bool delta_ship = true;        // ship only bins changed since the peer's LST
	bool apply_direct = true;      // apply on the partition's master node (no proxy)

	std::string tls_name_for(const std::string& dc) const {
		auto it = tls_names.find(dc);
		return it == tls_names.end() ? dc : it->second;
	}
	bool tls_on() const { return ! tls_cert.empty() || ! peer_keys.empty(); }
	const std::vector<std::string>* keys_for(const std::string& dc) const {
		auto it = peer_keys.find(dc);
		return it == peer_keys.end() ? nullptr : &it->second;
	}
	bool allowed(const sockaddr* sa) const; // peer-allow check
};

bool load_config(const std::string& path, Config& cfg, std::string& err);

} // namespace cexdr
