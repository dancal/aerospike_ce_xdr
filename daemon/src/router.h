// aerospike-ce-xdr - partition map of the local cluster, for applying
// received records directly on each partition's master node (no proxy hop
// through the local node).
//
// Every second: "node" + "peers-clear-std" on the local node list the
// cluster's nodes; "replicas:max=1" on every node gives the partitions it
// masters (base64 bitmap, highest regime wins). A partition nobody claims, or
// whose master is unreachable, is applied through the local node (which
// proxies) - routing is an optimization, never a correctness requirement.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "asclient.h"
#include "util.h"

namespace cexdr {

struct Config;

class Router {
public:
	struct Endpoint {
		std::string host;
		int port = 0;
		uint64_t node = 0;
	};

	~Router();

	void start(const Config& cfg);
	void stop();

	// Index of the master node of a partition; -1 - local node / unknown.
	int owner(uint32_t pid) const {
		int v = owner_[pid].load(std::memory_order_relaxed);
		return v == self_.load(std::memory_order_relaxed) ? -1 : v;
	}

	// Endpoint of a node index - false once that node left the cluster (its
	// index is then given to the next new node).
	bool endpoint(int ix, Endpoint& ep) const;

	uint32_t n_nodes() const { return n_nodes_.load(); }
	uint32_t n_mapped() const { return n_mapped_.load(); } // partitions with a known master
	uint64_t n_refreshes() const { return n_refreshes_.load(); }

private:
	void main_loop();
	bool refresh();
	int index_of(uint64_t node, const std::string& host, int port);
	void retire(const std::vector<Endpoint>& current);

	const Config* cfg_ = nullptr;
	std::thread thread_;
	std::atomic<bool> stop_{ false };

	std::array<std::atomic<int>, N_PARTITIONS> owner_{};
	std::atomic<int> self_{ -2 };
	mutable std::mutex lock_;
	std::vector<Endpoint> nodes_; // slot of a departed node: node 0, reused
	std::atomic<uint32_t> n_nodes_{ 0 };
	std::atomic<uint32_t> n_mapped_{ 0 };
	std::atomic<uint64_t> n_refreshes_{ 0 };
};

// Parsers (exposed for tests).
bool parse_peers_clear_std(const std::string& v, std::vector<Router::Endpoint>& out);
// "ns:regime,n,<b64>[,<b64>...];..." - master bitmap of namespace 'ns'.
bool parse_replicas_master(const std::string& v, const std::string& ns,
		uint32_t& regime, std::vector<bool>& pids);
bool base64_decode(const std::string& in, std::string& out);

} // namespace cexdr
