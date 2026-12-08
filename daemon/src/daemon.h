// aerospike-ce-xdr - shipper (local ring -> remote daemon), receiver (remote daemon ->
// local node), publisher (cluster view, checkpoints, safe-LUT), metrics.
//
// One daemon runs beside every node of a cluster. Each ships the changes its
// own node made as (acting) master; the shared _ce_xdr records hold every
// node's progress, from which the cluster-wide recovery and safe points are
// derived (see README "클러스터").
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "asclient.h"
#include "config.h"
#include "router.h"
#include "transport.h"

namespace cexdr {

// Partitions this node gained (became master of) - shipped by scan from a
// point every node of the cluster had reached.
struct GainWork {
	std::vector<bool> pids;
	uint64_t since = 0;
	uint32_t n = 0;
};

// Per remote DC state, shared by its shipper, the receiver and the publisher.
struct PeerState {
	PeerCfg cfg;

	// Outbound: every change this node made as master stamped below lst is
	// applied at the peer. Published (checkpointed) as eff_lst().
	std::atomic<uint64_t> lst{ 0 };
	// Lowest recovery point of pending partition-gain scans (0 - none).
	std::atomic<uint64_t> hold{ 0 };
	// Records lost to a partition handoff before they were shipped.
	std::atomic<uint64_t> skip_hold{ 0 };
	std::atomic<uint64_t> skip_hold_until{ 0 }; // mono ms
	// Cluster-wide (from the _ce_xdr records): min published LST of every
	// node (0 - unknown) and what the peer cluster told us about itself.
	std::atomic<uint64_t> cluster_lst{ 0 };
	std::atomic<uint64_t> inbound_lst{ 0 };  // max over this cluster's receivers
	std::atomic<uint64_t> inbound_rx{ 0 };   // received by this node
	std::atomic<uint32_t> nodes_reporting{ 0 };

	std::atomic<uint64_t> remote_epoch{ 0 };
	// Peer lost its data (cluster restart) - re-ship every bin, whatever its
	// origin, until a full recovery completes.
	std::atomic<bool> resync_all{ false };

	std::mutex gain_lock;
	GainWork gain;
	std::atomic<uint32_t> gain_pending{ 0 };

	std::atomic<bool> connected{ false };
	std::atomic<bool> recovering{ false };
	std::atomic<uint64_t> ring_seq{ 0 };
	std::atomic<uint64_t> ring_backlog{ 0 };
	std::atomic<uint64_t> n_records_shipped{ 0 };
	std::atomic<uint64_t> n_bins_shipped{ 0 };
	std::atomic<uint64_t> n_batches{ 0 };
	std::atomic<uint64_t> n_recoveries{ 0 };
	std::atomic<uint64_t> n_gain_recoveries{ 0 };
	std::atomic<uint64_t> n_handoff_skips{ 0 };
	std::atomic<uint64_t> n_ship_errors{ 0 };
	std::atomic<uint64_t> n_skipped_remote{ 0 }; // rejected permanently by peer
	std::atomic<uint64_t> n_ring_gaps{ 0 }; // change ring overflowed under us
	std::atomic<uint64_t> n_scan_catchups{ 0 }; // backlog -> catch up by scan
	std::atomic<uint64_t> n_connects{ 0 };
	std::atomic<uint64_t> n_delta_records{ 0 }; // shipped with changed bins only
	std::atomic<uint64_t> n_need_full{ 0 };     // ... re-shipped in full (absent at peer)
	std::atomic<uint64_t> n_read_errors{ 0 };   // local records that could not be read
	std::atomic<uint32_t> streams{ 0 };         // connected streams
	std::atomic<bool> link_tls{ false };
	std::atomic<bool> link_zstd{ false };
	ByteCounters bytes;                         // outbound link

	// Acked-state cache (shipper thread only): per digest the newest bin
	// stamp of a shipped state the peer acknowledged - it has every bin this
	// DC stamped up to there, so a delta needs only newer ones. Direct-mapped,
	// bounded; invalidated wholesale by a cluster change (another node may
	// have stamped older bins meanwhile) or peer data loss.
	struct AckedSlot {
		Digest d{};
		uint64_t upto = 0;
		uint64_t gen = 0;
	};
	std::vector<AckedSlot> acked;
	uint64_t acked_gen = 1;

	uint64_t eff_lst() const;
};

struct ReceiverStats {
	std::atomic<uint64_t> n_batches{ 0 };
	std::atomic<uint64_t> n_applied{ 0 };
	std::atomic<uint64_t> n_lost{ 0 };
	std::atomic<uint64_t> n_skipped{ 0 };
	std::atomic<uint64_t> n_failed{ 0 };
	std::atomic<uint64_t> n_abandoned{ 0 };    // not applied - their connection was gone
	std::atomic<uint64_t> n_connections{ 0 };
	std::atomic<uint64_t> n_active{ 0 };
	std::atomic<uint64_t> n_need_full{ 0 };    // delta records absent here
	std::atomic<uint64_t> n_direct{ 0 };       // applied on the partition's master
	std::atomic<uint64_t> n_local{ 0 };        // applied through the local node
	std::atomic<uint64_t> n_direct_fallback{ 0 };
	std::atomic<uint64_t> n_rejected_addr{ 0 }; // not in peer-allow
	std::atomic<uint64_t> n_rejected_tls{ 0 };  // handshake / certificate
	std::atomic<uint64_t> n_rejected_hello{ 0 };
	std::atomic<uint64_t> n_rejected_limit{ 0 }; // over max-connections
	ByteCounters bytes;                         // inbound links
};

struct ApplyJob {
	uint64_t id = 0;
	std::vector<RecMeta> recs;
	std::atomic<size_t> next{ 0 };
	std::atomic<size_t> done{ 0 };
	std::atomic<uint32_t> applied{ 0 }, lost{ 0 }, skipped{ 0 }, failed{ 0 };
	std::atomic<uint32_t> abandoned{ 0 }; // of failed: not tried (cancelled)
	std::mutex nf_lock;
	std::vector<Digest> need_full;
	// Set when the connection that sent the batch is gone: nobody waits for
	// the result (the sender ships again), so the rest is not applied.
	std::shared_ptr<std::atomic<bool>> cancel;

	bool cancelled() const { return cancel && cancel->load(); }
	void finish();
	// False if it gave up - cancelled, or the daemon is stopping.
	bool wait();

private:
	std::mutex m;
	std::condition_variable cv;
	bool finished = false;
};

class ApplyPool {
public:
	void start(const Config& cfg, const Router* router, ReceiverStats* stats);
	void stop(); // joins the workers (g_stop is set)
	void submit(const std::shared_ptr<ApplyJob>& job);
	size_t queued();

private:
	struct Worker;

	void worker(Worker& w);
	void apply_one(Worker& w, ApplyJob& job, const RecMeta& rec);

	const Config* cfg_ = nullptr;
	const Router* router_ = nullptr;
	ReceiverStats* stats_ = nullptr;

	std::mutex lock_;
	std::condition_variable cv_;
	std::deque<std::shared_ptr<ApplyJob>> jobs_;
	std::vector<std::thread> threads_;
};

// The connections (streams) to one peer. Batches go round-robin; their acks
// are awaited in send order (each stream acknowledges in order).
struct Link {
	std::vector<std::unique_ptr<Conn>> s;
	size_t rr = 0;

	bool up() const { return ! s.empty(); }
	Conn& ctl() { return *s[0]; }
	void close() { s.clear(); rr = 0; }
};

class Daemon {
public:
	explicit Daemon(Config cfg);

	// TLS contexts from the config (before run()).
	bool init(std::string& err);

	int run(); // blocks until g_stop

	std::string stats_json();
	std::string metrics_text();

private:
	void shipper_main(PeerState* peer);
	void receiver_main();
	void connection_main(int fd, std::string from);
	void admin_main();
	void admin_conn(int fd);

	// Inbound connections (peer and admin): each runs in its own detached
	// thread, registered here so a stop can unblock and wait for them.
	struct InConn {
		Conn* conn = nullptr;
		std::atomic<bool> peer{ false };      // said HELLO
		std::atomic<uint64_t> last_rx{ 0 };   // mono ms of the last frame
	};
	bool conn_slot(size_t limit);     // a thread's slot (false - none left)
	void conn_release();              // ... returned, as the thread's last act
	bool conn_begin(InConn* ic);      // false - stopping
	void conn_end(InConn* ic);
	void stop_connections();
	uint64_t inbound_max_idle_ms();
	void publisher_main();
	void metrics_main();

	// Shipper helpers.
	bool peer_connect(PeerState* peer, size_t& addr_ix, Link& link,
			uint64_t& remote_epoch);
	bool open_stream(PeerState* peer, const PeerAddr& a, bool first,
			std::unique_ptr<Conn>& out, uint64_t& remote_epoch);
	// since - ship only the bins this DC stamped at or after it (0 - all).
	// full_round - these are records the peer asked for in full.
	bool ship_digests(PeerState* peer, Link& link, LocalClient& lc,
			const std::vector<Digest>& digests, bool all_bins, uint64_t since,
			std::vector<Digest>* missing, bool full_round = false);
	struct Inflight {
		uint64_t id;
		size_t stream;
		size_t n_recs;
		uint64_t n_bins;
		size_t bytes; // encoded batch
		uint64_t gen; // acked-cache generation the batch's floors were chosen under
		std::vector<std::pair<Digest, uint64_t>> upto; // digest, newest bin stamp
	};
	uint64_t acked_gen(PeerState* peer) const;

	bool send_batch(PeerState* peer, Link& link, const std::vector<RecMeta>& recs,
			uint64_t gen, std::deque<Inflight>& inflight);
	bool wait_ack(PeerState* peer, Link& link, std::deque<Inflight>& inflight,
			std::vector<Digest>& need_full);
	bool recover(PeerState* peer, Link& link, LocalClient& lc, uint64_t& seq,
			uint64_t& epoch, bool& need_recovery);
	// since - scan filter (record LUT); delta_floor - as ship_digests' since.
	bool scan_ship(PeerState* peer, Link& link, LocalClient& lc,
			const std::vector<bool>* pids, uint64_t since, uint64_t delta_floor,
			bool all_bins, uint64_t& n_digests, bool& need_recovery);
	bool recover_gain(PeerState* peer, Link& link, LocalClient& lc,
			bool& need_recovery);
	bool heartbeat(PeerState* peer, Link& link, uint64_t& remote_epoch);
	uint64_t delta_since(PeerState* peer) const;
	void handle_remote_epoch(PeerState* peer, uint64_t epoch, bool& need_recovery);

	// Cluster metadata (_ce_xdr records).
	Digest meta_digest(const std::string& id) const;
	Digest out_digest(const PeerState* peer) const;
	Digest in_digest(const PeerState* peer) const;
	Digest epoch_digest() const;
	void load_checkpoint(PeerState* peer, LocalClient& lc);
	void checkpoint(PeerState* peer, LocalClient& lc, uint64_t now_ms);
	bool cluster_floor(PeerState* peer, LocalClient& lc, uint64_t now_ms,
			uint64_t retain_ms, bool require_all, uint64_t& floor,
			uint32_t* n_reporting, std::vector<uint64_t>* missing);
	bool check_cluster_epoch(LocalClient& lc, bool create);
	void refresh_cluster(LocalClient& lc, uint64_t now_ms);

	PeerState* peer_by_name(const std::string& name);

	Config cfg_;
	std::vector<std::unique_ptr<PeerState>> peers_;
	ReceiverStats rstats_;
	ApplyPool apply_pool_;
	Router router_;
	Tls tls_;
	NetOpts net_;
	std::atomic<bool> paused_{ false };
	std::atomic<uint8_t> local_src_{ 0 };
	std::atomic<uint64_t> local_epoch_{ 0 };
	std::atomic<uint64_t> local_now_ms_{ 0 };
	std::atomic<uint64_t> safe_lut_{ 0 };
	std::atomic<uint64_t> n_tombstones_{ 0 };
	std::atomic<uint64_t> n_raided_{ 0 };
	std::atomic<uint64_t> n_objects_{ 0 };
	std::atomic<uint64_t> ring_next_{ 0 };
	std::atomic<uint64_t> ring_overwritten_{ 0 };
	std::atomic<uint64_t> start_ms_{ 0 };
	std::atomic<uint64_t> n_scan_pages_{ 0 }; // partitions scanned in pages

	// Cluster.
	std::atomic<uint64_t> node_id_{ 0 };
	std::atomic<uint64_t> cluster_key_{ 0 };
	std::atomic<uint32_t> cluster_size_{ 0 };
	std::atomic<uint32_t> n_masters_{ 0 };
	std::atomic<uint64_t> cluster_epoch_{ 0 };
	std::atomic<uint64_t> n_cluster_changes_{ 0 };
	std::atomic<uint64_t> n_partitions_gained_{ 0 };
	std::array<std::atomic<bool>, N_PARTITIONS> owned_{};
	bool owned_init_ = false;
	std::mutex cluster_lock_;
	std::vector<uint64_t> cluster_nodes_;
	uint32_t epoch_missing_ = 0;

	uint64_t batch_id_ = 0;
	std::mutex batch_id_lock_;

	std::mutex conns_lock_;
	std::condition_variable conns_cv_;
	std::set<InConn*> conns_;
	size_t n_conn_threads_ = 0;
};

std::string b36(uint64_t v);

} // namespace cexdr
