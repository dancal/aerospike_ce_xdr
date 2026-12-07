// aerospike-ce-xdr - shipper (local ring -> remote daemon), receiver (remote daemon ->
// local node), safe-LUT publisher.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "asclient.h"
#include "config.h"

namespace cexdr {

// Per remote DC state, shared by its shipper, the receiver and the publisher.
struct PeerState {
	PeerCfg cfg;

	// Outbound: every local change stamped below lst is applied at the peer.
	std::atomic<uint64_t> lst{ 0 };
	// Inbound: every peer change stamped below this is applied here.
	std::atomic<uint64_t> inbound_lst{ 0 };
	std::atomic<uint64_t> remote_epoch{ 0 };
	// Peer lost its data (server restart) - re-ship every bin, whatever its
	// origin, until a full recovery completes.
	std::atomic<bool> resync_all{ false };

	std::atomic<bool> connected{ false };
	std::atomic<bool> recovering{ false };
	std::atomic<uint64_t> ring_seq{ 0 };
	std::atomic<uint64_t> n_records_shipped{ 0 };
	std::atomic<uint64_t> n_bins_shipped{ 0 };
	std::atomic<uint64_t> n_batches{ 0 };
	std::atomic<uint64_t> n_recoveries{ 0 };
	std::atomic<uint64_t> n_ship_errors{ 0 };
	std::atomic<uint64_t> n_skipped_remote{ 0 }; // rejected permanently by peer
	std::atomic<uint64_t> n_ring_gaps{ 0 }; // change ring overflowed under us
	std::atomic<uint64_t> n_scan_catchups{ 0 }; // backlog -> catch up by scan
};

struct ReceiverStats {
	std::atomic<uint64_t> n_batches{ 0 };
	std::atomic<uint64_t> n_applied{ 0 };
	std::atomic<uint64_t> n_lost{ 0 };
	std::atomic<uint64_t> n_skipped{ 0 };
	std::atomic<uint64_t> n_failed{ 0 };
	std::atomic<uint64_t> n_connections{ 0 };
};

struct ApplyJob {
	uint64_t id = 0;
	std::vector<RecMeta> recs;
	std::atomic<size_t> next{ 0 };
	std::atomic<size_t> done{ 0 };
	std::atomic<uint32_t> applied{ 0 }, lost{ 0 }, skipped{ 0 }, failed{ 0 };

	void finish();
	void wait();

private:
	std::mutex m;
	std::condition_variable cv;
	bool finished = false;
};

class ApplyPool {
public:
	void start(const Config& cfg);
	void submit(const std::shared_ptr<ApplyJob>& job);

private:
	void worker(LocalClient& lc);
	void apply_one(LocalClient& lc, ApplyJob& job, const RecMeta& rec);

	std::mutex lock_;
	std::condition_variable cv_;
	std::deque<std::shared_ptr<ApplyJob>> jobs_;
	std::vector<std::thread> threads_;
};

class Daemon {
public:
	explicit Daemon(Config cfg);

	int run(); // blocks until g_stop

	std::string stats_json();

private:
	void shipper_main(PeerState* peer);
	void receiver_main();
	void connection_main(int fd, std::string from);
	void publisher_main();

	// Shipper helpers.
	bool peer_connect(PeerState* peer, int& fd, uint64_t& remote_epoch);
	bool ship_digests(PeerState* peer, int fd, LocalClient& lc,
			const std::vector<Digest>& digests, uint8_t local_src, bool all_bins);
	struct Inflight {
		uint64_t id;
		size_t n_recs;
		uint64_t n_bins;
	};

	bool send_batch(PeerState* peer, int fd, const std::vector<RecMeta>& recs,
			std::deque<Inflight>& inflight);
	bool wait_ack(PeerState* peer, int fd, std::deque<Inflight>& inflight);
	bool recover(PeerState* peer, int fd, LocalClient& lc, uint64_t& seq,
			uint64_t& epoch, bool& need_recovery);
	bool heartbeat(PeerState* peer, int fd, uint64_t& remote_epoch);
	void handle_remote_epoch(PeerState* peer, uint64_t epoch, bool& need_recovery);
	void checkpoint(PeerState* peer, LocalClient& lc);
	void load_checkpoint(PeerState* peer, LocalClient& lc);
	Digest checkpoint_digest(const PeerState* peer) const;


	PeerState* peer_by_name(const std::string& name);

	Config cfg_;
	std::vector<std::unique_ptr<PeerState>> peers_;
	ReceiverStats rstats_;
	ApplyPool apply_pool_;
	std::atomic<bool> paused_{ false };
	std::atomic<uint8_t> local_src_{ 0 };
	std::atomic<uint64_t> local_epoch_{ 0 };
	std::atomic<uint64_t> local_now_ms_{ 0 };
	std::atomic<uint64_t> safe_lut_{ 0 };
	std::atomic<uint64_t> n_tombstones_{ 0 };
	std::atomic<uint64_t> n_raided_{ 0 };
	std::atomic<uint64_t> ring_next_{ 0 };
	std::atomic<uint64_t> ring_overwritten_{ 0 };
	uint64_t batch_id_ = 0;
	std::mutex batch_id_lock_;
};

} // namespace cexdr
