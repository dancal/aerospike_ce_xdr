#include "daemon.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <climits>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "peer.h"

namespace cexdr {

constexpr uint32_t N_PARTITIONS = 4096;
constexpr int MAX_APPLY_ATTEMPTS = 6;

Daemon::Daemon(Config cfg) : cfg_(std::move(cfg))
{
	for (const auto& p : cfg_.peers) {
		auto ps = std::make_unique<PeerState>();
		ps->cfg = p;
		peers_.push_back(std::move(ps));
	}
}

PeerState*
Daemon::peer_by_name(const std::string& name)
{
	for (auto& p : peers_) {
		if (p->cfg.name == name) {
			return p.get();
		}
	}

	return nullptr;
}

int
Daemon::run()
{
	LOG_I("aerospike-ce-xdr starting - dc %s namespace %s local %s:%d listen %s:%d",
			cfg_.dc_name.c_str(), cfg_.ns.c_str(), cfg_.as_host.c_str(),
			cfg_.as_port, cfg_.listen_host.c_str(), cfg_.listen_port);

	// Wait for the local node - we need its src-id before talking to peers.
	{
		LocalClient lc(cfg_.as_host, cfg_.as_port, cfg_.ns);
		Status st;

		while (! g_stop.load()) {
			if (lc.status(st)) {
				break;
			}

			LOG_W("local aerospike %s:%d not ready (or namespace %s not XDR-enabled) - retrying",
					cfg_.as_host.c_str(), cfg_.as_port, cfg_.ns.c_str());
			sleep_ms(1000);
		}

		if (g_stop.load()) {
			return 0;
		}

		local_src_ = st.src_id;
		local_epoch_ = st.epoch;
		LOG_I("local node src-id %u epoch %lx ring-next %lu", st.src_id,
				st.epoch, st.next_seq);
	}

	for (const auto& p : peers_) {
		LOG_I("peer %s at %s:%d", p->cfg.name.c_str(), p->cfg.host.c_str(),
				p->cfg.port);
	}

	apply_pool_.start(cfg_);

	std::thread receiver([this] { receiver_main(); });
	std::thread publisher([this] { publisher_main(); });
	std::vector<std::thread> shippers;

	for (auto& p : peers_) {
		PeerState* ps = p.get();
		shippers.emplace_back([this, ps] { shipper_main(ps); });
	}

	for (auto& t : shippers) {
		t.join();
	}

	publisher.join();
	receiver.join();

	LOG_I("aerospike-ce-xdr stopped");

	return 0;
}

//==============================================================================
// Shipper - one per peer.
//

Digest
Daemon::checkpoint_digest(const PeerState* peer) const
{
	// Synthetic digest - the checkpoint record is addressed by digest only.
	std::string id = "aerospike-ce-xdr-lst:" + cfg_.dc_name + "->" + peer->cfg.name;
	Digest d{};
	uint64_t h = 1469598103934665603ULL;

	for (size_t i = 0; i < d.size(); i++) {
		for (char c : id) {
			h ^= (uint8_t)c;
			h *= 1099511628211ULL;
		}

		h ^= i;
		h *= 1099511628211ULL;
		d[i] = (uint8_t)(h >> 24);
	}

	return d;
}

void
Daemon::load_checkpoint(PeerState* peer, LocalClient& lc)
{
	std::vector<std::pair<std::string, int64_t>> bins;
	bool found = false;

	while (! g_stop.load()) {
		if (lc.get_ints(checkpoint_digest(peer), bins, found)) {
			break;
		}

		LOG_W("[%s] cannot read checkpoint - retrying", peer->cfg.name.c_str());
		sleep_ms(1000);
	}

	for (const auto& b : bins) {
		if (b.first == "lst") {
			peer->lst = (uint64_t)b.second;
		}
		else if (b.first == "repoch") {
			peer->remote_epoch = (uint64_t)b.second;
		}
		else if (b.first == "resync") {
			peer->resync_all = b.second != 0;
		}
	}

	LOG_I("[%s] checkpoint %s - lst %lu remote-epoch %lx", peer->cfg.name.c_str(),
			found ? "loaded" : "absent (full sync)", peer->lst.load(),
			peer->remote_epoch.load());
}

void
Daemon::checkpoint(PeerState* peer, LocalClient& lc)
{
	int rc = lc.put_ints(checkpoint_digest(peer),
			{ { "lst", (int64_t)peer->lst.load() },
			  { "repoch", (int64_t)peer->remote_epoch.load() },
			  { "resync", peer->resync_all.load() ? 1 : 0 } });

	if (rc != AS_OK) {
		LOG_W("[%s] checkpoint write failed - rc %d", peer->cfg.name.c_str(), rc);
	}
}

bool
Daemon::peer_connect(PeerState* peer, int& fd, uint64_t& remote_epoch)
{
	fd = tcp_connect(peer->cfg.host, peer->cfg.port, cfg_.connect_timeout_ms);

	if (fd >= 0) {
		set_timeouts(fd, cfg_.peer_timeout_ms);
		set_keepalive(fd);
	}

	if (fd < 0) {
		return false;
	}

	Writer w;

	w.u8(PEER_PROTO_VERSION);
	w.u8(local_src_.load());
	w.str16(cfg_.dc_name);
	w.str16(cfg_.ns);

	uint8_t type = 0;
	std::string resp;

	if (! send_frame(fd, F_HELLO, w.b) || ! recv_frame(fd, type, resp) ||
			type != F_HELLO_ACK) {
		close_fd(fd);
		return false;
	}

	Reader r(resp);
	uint8_t remote_src = r.u8();
	std::string remote_dc = r.str16();

	remote_epoch = r.u64le();

	if (! r.ok() || remote_src == 0 || remote_src == local_src_.load()) {
		LOG_E("[%s] bad hello-ack (remote src-id %u, local %u)",
				peer->cfg.name.c_str(), remote_src, local_src_.load());
		close_fd(fd);
		return false;
	}

	LOG_I("[%s] connected - remote dc %s src-id %u server-epoch %lx",
			peer->cfg.name.c_str(), remote_dc.c_str(), remote_src, remote_epoch);

	peer->connected = true;

	return true;
}

void
Daemon::handle_remote_epoch(PeerState* peer, uint64_t epoch, bool& need_recovery)
{
	if (epoch == 0) {
		return; // remote couldn't tell
	}

	uint64_t known = peer->remote_epoch.load();

	if (known == epoch) {
		return;
	}

	if (known != 0) {
		// Remote node restarted - with in-memory storage its data is gone, so
		// re-ship everything we have (LWW makes this idempotent).
		LOG_W("[%s] remote server restarted (epoch %lx -> %lx) - full resync",
				peer->cfg.name.c_str(), known, epoch);
		peer->lst = 0;
		peer->resync_all = true;
		need_recovery = true;
	}

	peer->remote_epoch = epoch;
}

bool
Daemon::heartbeat(PeerState* peer, int fd, uint64_t& remote_epoch)
{
	Writer w;

	w.u64le(peer->lst.load());

	uint8_t type = 0;
	std::string resp;

	if (! send_frame(fd, F_HEARTBEAT, w.b) || ! recv_frame(fd, type, resp) ||
			type != F_HB_ACK) {
		return false;
	}

	Reader r(resp);

	remote_epoch = r.u64le();

	return r.ok();
}

bool
Daemon::send_batch(PeerState* peer, int fd, const std::vector<RecMeta>& recs,
		std::deque<Inflight>& inflight)
{
	uint64_t id;

	{
		std::lock_guard<std::mutex> g(batch_id_lock_);
		id = ++batch_id_;
	}

	Writer w;
	uint64_t n_bins = 0;

	w.u64le(id);
	w.u32le((uint32_t)recs.size());

	for (const auto& r : recs) {
		encode_record(w, r);
		n_bins += r.bins.size();
	}

	if (! send_frame(fd, F_BATCH, w.b)) {
		LOG_W("[%s] batch %lu - send failed", peer->cfg.name.c_str(), id);
		return false;
	}

	inflight.push_back({ id, recs.size(), n_bins });

	return true;
}

bool
Daemon::wait_ack(PeerState* peer, int fd, std::deque<Inflight>& inflight)
{
	Inflight b = inflight.front();

	inflight.pop_front();

	uint8_t type = 0;
	std::string resp;

	if (! recv_frame(fd, type, resp) || type != F_BATCH_ACK) {
		LOG_W("[%s] batch %lu - no ack (transport failure)", peer->cfg.name.c_str(),
				b.id);
		return false;
	}

	Reader r(resp);
	uint64_t ack_id = r.u64le();
	uint32_t applied = r.u32le();
	uint32_t lost = r.u32le();
	uint32_t skipped = r.u32le();
	uint32_t failed = r.u32le();

	if (! r.ok() || ack_id != b.id) {
		LOG_W("[%s] batch %lu - bad ack", peer->cfg.name.c_str(), b.id);
		return false;
	}

	LOG_D("[%s] batch %lu - %zu records: applied %u lost %u skipped %u failed %u",
			peer->cfg.name.c_str(), b.id, b.n_recs, applied, lost, skipped, failed);

	if (skipped != 0) {
		peer->n_skipped_remote += skipped;
	}

	if (failed != 0) {
		LOG_W("[%s] batch %lu - %u records failed transiently at peer - will retry",
				peer->cfg.name.c_str(), b.id, failed);
		return false;
	}

	peer->n_batches++;
	peer->n_records_shipped += b.n_recs;
	peer->n_bins_shipped += b.n_bins;

	return true;
}

// Ships the records of the given digests. Batches are pipelined (up to
// max-inflight-batches unacknowledged) to hide WAN round trips; returns only
// once every batch is acknowledged, so callers may then advance the LST.
bool
Daemon::ship_digests(PeerState* peer, int fd, LocalClient& lc,
		const std::vector<Digest>& digests, uint8_t local_src, bool all_bins)
{
	std::deque<Inflight> inflight;

	for (size_t i = 0; i < digests.size(); i += cfg_.batch_records) {
		size_t end = std::min(digests.size(), i + cfg_.batch_records);
		std::vector<Digest> chunk(digests.begin() + (long)i,
				digests.begin() + (long)end);
		std::vector<RecMeta> metas;

		if (! lc.read_meta(chunk, metas)) {
			LOG_W("[%s] local read-meta failed", peer->cfg.name.c_str());
			return false;
		}

		std::vector<RecMeta> out;

		for (auto& m : metas) {
			if (m.found != 1) {
				continue; // gone (expired, truncated, raided) - nothing to ship
			}

			// By default ship the full record state - every bin with its own
			// stamp, whatever its origin. Bins the peer already has lose there
			// (equal stamp), but bins it lost meanwhile (e.g. the record
			// expired there during an outage) come back, and a TTL-only change
			// (touch) still carries its void-time. ship-local-bins-only trades
			// that for bandwidth (only bins this DC originated).
			std::vector<BinMeta> local;

			for (auto& b : m.bins) {
				if (all_bins || ! cfg_.ship_local_bins_only || b.src == local_src) {
					local.push_back(std::move(b));
				}
			}

			if (local.empty()) {
				continue;
			}

			m.bins = std::move(local);
			out.push_back(std::move(m));
		}

		if (out.empty()) {
			continue;
		}

		while (inflight.size() >= cfg_.max_inflight_batches) {
			if (! wait_ack(peer, fd, inflight)) {
				return false;
			}
		}

		if (! send_batch(peer, fd, out, inflight)) {
			return false;
		}
	}

	while (! inflight.empty()) {
		if (! wait_ack(peer, fd, inflight)) {
			return false;
		}
	}

	return true;
}

bool
Daemon::recover(PeerState* peer, int fd, LocalClient& lc, uint64_t& seq,
		uint64_t& epoch, bool& need_recovery)
{
	Status st;

	if (! lc.status(st)) {
		return false;
	}

	peer->recovering = true;

	uint64_t since = peer->lst.load();
	bool all_bins = peer->resync_all.load();
	uint64_t n_digests = 0;
	uint64_t t0 = mono_ms();
	uint64_t last_hb = t0;

	LOG_I("[%s] recovery start - scanning records with lut > %lu (ring-next %lu)%s",
			peer->cfg.name.c_str(), since, st.next_seq,
			all_bins ? " - shipping all bins (peer data loss)" : "");

	for (uint32_t pb = 0; pb < N_PARTITIONS && ! g_stop.load();
			pb += cfg_.scan_pids_per_req) {
		uint32_t pe = std::min(N_PARTITIONS, pb + cfg_.scan_pids_per_req);
		std::vector<ScanPart> parts;

		if (! lc.scan(pb, pe, since, parts)) {
			LOG_W("[%s] recovery scan failed at pid %u", peer->cfg.name.c_str(), pb);
			peer->recovering = false;
			return false;
		}

		std::vector<Digest> digests;

		for (auto& p : parts) {
			if (! p.complete) {
				LOG_W("[%s] recovery - pid %u truncated at %zu digests",
						peer->cfg.name.c_str(), p.pid, p.digests.size());
			}

			digests.insert(digests.end(), p.digests.begin(), p.digests.end());
		}

		n_digests += digests.size();

		if (! ship_digests(peer, fd, lc, digests, local_src_.load(), all_bins)) {
			peer->recovering = false;
			return false;
		}

		if (mono_ms() - last_hb >= cfg_.heartbeat_ms) {
			uint64_t re = 0;

			if (! heartbeat(peer, fd, re)) {
				peer->recovering = false;
				return false;
			}

			bool restart = false;

			handle_remote_epoch(peer, re, restart);

			if (restart) {
				peer->recovering = false;
				need_recovery = true;
				return true; // restart recovery from lst 0
			}

			last_hb = mono_ms();
		}
	}

	if (g_stop.load()) {
		peer->recovering = false;
		return false;
	}

	seq = st.next_seq;
	epoch = st.epoch;
	local_epoch_ = st.epoch;

	if (st.now_ms > cfg_.lst_margin_ms) {
		uint64_t cand = st.now_ms - cfg_.lst_margin_ms;

		if (cand > peer->lst.load()) {
			peer->lst = cand;
		}
	}

	if (all_bins) {
		peer->resync_all = false;
	}

	peer->n_recoveries++;
	peer->recovering = false;
	need_recovery = false;

	LOG_I("[%s] recovery done - %lu candidate records in %lu ms, lst now %lu",
			peer->cfg.name.c_str(), n_digests, mono_ms() - t0, peer->lst.load());

	return true;
}

void
Daemon::shipper_main(PeerState* peer)
{
	const char* name = peer->cfg.name.c_str();
	LocalClient lc(cfg_.as_host, cfg_.as_port, cfg_.ns);

	load_checkpoint(peer, lc);

	int fd = -1;
	bool need_recovery = true; // always catch up from the checkpoint first
	uint64_t seq = 0;
	uint64_t epoch = 0;
	uint64_t backoff = 100;
	uint64_t last_hb = 0;
	uint64_t last_ckpt = 0;
	uint64_t last_lost_warn = 0;
	uint64_t last_switch_log = 0;

	auto drop = [&](const char* why) {
		if (fd >= 0) {
			LOG_W("[%s] dropping connection - %s", name, why);
		}

		close_fd(fd);
		peer->connected = false;
	};

	while (! g_stop.load()) {
		if (paused_.load()) {
			drop("paused");
			sleep_ms(100);
			continue;
		}

		if (fd < 0) {
			uint64_t re = 0;

			if (! peer_connect(peer, fd, re)) {
				sleep_ms(backoff);
				backoff = std::min<uint64_t>(backoff * 2, cfg_.reconnect_max_backoff_ms);
				continue;
			}

			backoff = 100;
			handle_remote_epoch(peer, re, need_recovery);
		}

		if (need_recovery) {
			if (! recover(peer, fd, lc, seq, epoch, need_recovery)) {
				peer->n_ship_errors++;
				drop("recovery failed");
				sleep_ms(1000);
			}

			checkpoint(peer, lc);
			continue;
		}

		Status st;

		if (! lc.status(st)) {
			sleep_ms(500);
			continue;
		}

		local_now_ms_ = st.now_ms;

		if (st.epoch != epoch) {
			LOG_W("[%s] local server restarted (epoch %lx -> %lx) - recovering",
					name, epoch, st.epoch);
			need_recovery = true;
			continue;
		}

		// Far behind (writes outpace shipping)? A scan ships each changed
		// record once, while the ring would ship every single update.
		uint64_t backlog = st.next_seq > seq ? st.next_seq - seq : 0;

		if (cfg_.scan_catchup_min_backlog != 0 &&
				backlog > std::max(cfg_.scan_catchup_min_backlog, st.n_objects)) {
			if (mono_ms() - last_switch_log > 10000) {
				LOG_I("[%s] ring backlog %lu > max(%lu, %lu objects) - catching up by scan",
						name, backlog, cfg_.scan_catchup_min_backlog, st.n_objects);
				last_switch_log = mono_ms();
			}

			peer->n_scan_catchups++;
			need_recovery = true;
			continue;
		}

		PullResult pr;

		if (! lc.pull(seq, cfg_.pull_max, pr)) {
			sleep_ms(500);
			continue;
		}

		if (pr.epoch != epoch) {
			need_recovery = true;
			continue;
		}

		if (pr.start > seq) {
			if (mono_ms() - last_lost_warn > 10000) {
				LOG_W("[%s] change ring overflowed (wanted seq %lu, oldest %lu) - recovering from lst %lu",
						name, seq, pr.start, peer->lst.load());
				last_lost_warn = mono_ms();
			}

			peer->n_ring_gaps++;
			need_recovery = true;
			continue;
		}

		uint64_t max_lut = 0;

		if (! pr.entries.empty()) {
			std::unordered_set<Digest, DigestHash> seen;
			std::vector<Digest> digests;

			digests.reserve(pr.entries.size());

			for (const auto& e : pr.entries) {
				max_lut = std::max(max_lut, e.lut);

				if (seen.insert(e.digest).second) {
					digests.push_back(e.digest);
				}
			}

			if (! ship_digests(peer, fd, lc, digests, local_src_.load(), false)) {
				peer->n_ship_errors++;
				drop("ship failed");
				sleep_ms(500);
				continue;
			}

			seq = pr.end;
			peer->ring_seq = seq;
		}

		// Advance LST - everything stamped below it is applied at the peer.
		uint64_t horizon = pr.end >= st.next_seq ? st.now_ms :
				std::min(st.now_ms, max_lut);

		if (horizon > cfg_.lst_margin_ms) {
			uint64_t cand = horizon - cfg_.lst_margin_ms;

			if (cand > peer->lst.load()) {
				peer->lst = cand;
			}
		}

		uint64_t now = mono_ms();

		if (now - last_hb >= cfg_.heartbeat_ms) {
			uint64_t re = 0;

			if (! heartbeat(peer, fd, re)) {
				peer->n_ship_errors++;
				drop("heartbeat failed");
				continue;
			}

			handle_remote_epoch(peer, re, need_recovery);
			last_hb = now;
		}

		if (now - last_ckpt >= cfg_.checkpoint_ms) {
			checkpoint(peer, lc);
			last_ckpt = now;
		}

		if (pr.entries.empty()) {
			sleep_ms(cfg_.pull_interval_ms);
		}
	}

	checkpoint(peer, lc);
	close_fd(fd);
	peer->connected = false;
}

//==============================================================================
// Receiver - applies batches shipped by peers.
//

void
Daemon::receiver_main()
{
	int lfd = -1;

	while (! g_stop.load()) {
		lfd = tcp_listen(cfg_.listen_host, cfg_.listen_port);

		if (lfd >= 0) {
			break;
		}

		LOG_W("cannot listen on %s:%d - retrying", cfg_.listen_host.c_str(),
				cfg_.listen_port);
		sleep_ms(1000);
	}

	LOG_I("receiver listening on %s:%d", cfg_.listen_host.c_str(),
			cfg_.listen_port);

	while (! g_stop.load()) {
		struct pollfd pfd = { lfd, POLLIN, 0 };

		if (poll(&pfd, 1, 200) != 1) {
			continue;
		}

		struct sockaddr_storage sa;
		socklen_t sl = sizeof(sa);
		int fd = accept4(lfd, (struct sockaddr*)&sa, &sl, SOCK_CLOEXEC);

		if (fd < 0) {
			continue;
		}

		char host[64] = "?";
		getnameinfo((struct sockaddr*)&sa, sl, host, sizeof(host), nullptr, 0,
				NI_NUMERICHOST);

		rstats_.n_connections++;

		std::string from(host);
		std::thread([this, fd, from] { connection_main(fd, from); }).detach();
	}

	close_fd(lfd);
}

//------------------------------------------------------------------------------
// Apply pool - shared by all inbound connections. Every worker owns a local
// connection. Batches are applied concurrently (LWW makes the order of
// application irrelevant); each connection acknowledges them in order.
//

void
ApplyPool::start(const Config& cfg)
{
	for (uint32_t i = 0; i < cfg.apply_threads; i++) {
		threads_.emplace_back([this, &cfg] {
			LocalClient lc(cfg.as_host, cfg.as_port, cfg.ns);
			worker(lc);
		});
	}
}

void
ApplyPool::submit(const std::shared_ptr<ApplyJob>& job)
{
	if (job->recs.empty()) {
		job->finish();
		return;
	}

	{
		std::lock_guard<std::mutex> g(lock_);
		jobs_.push_back(job);
	}

	cv_.notify_all();
}

void
ApplyPool::worker(LocalClient& lc)
{
	constexpr size_t CHUNK = 16;

	while (! g_stop.load()) {
		std::shared_ptr<ApplyJob> job;
		size_t from = 0;

		{
			std::unique_lock<std::mutex> g(lock_);

			cv_.wait_for(g, std::chrono::milliseconds(200),
					[this] { return ! jobs_.empty(); });

			if (jobs_.empty()) {
				continue;
			}

			job = jobs_.front();
			from = job->next.fetch_add(CHUNK);

			if (from + CHUNK >= job->recs.size()) {
				jobs_.pop_front(); // last chunk claimed
			}

			if (from >= job->recs.size()) {
				continue;
			}
		}

		size_t to = std::min(job->recs.size(), from + CHUNK);

		for (size_t i = from; i < to; i++) {
			apply_one(lc, *job, job->recs[i]);
		}

		if (job->done.fetch_add(to - from) + (to - from) == job->recs.size()) {
			job->finish();
		}
	}
}

void
ApplyPool::apply_one(LocalClient& lc, ApplyJob& job, const RecMeta& rec)
{
	int rc = ERR_NET;

	for (int attempt = 0; attempt < MAX_APPLY_ATTEMPTS; attempt++) {
		rc = lc.xdr_write(rec);

		if (rc == AS_OK || rc == AS_ERR_LOST_CONFLICT || is_permanent_error(rc)) {
			break;
		}

		// Transient (busy, timeout, partitions unavailable, ...).
		sleep_ms(20 * (uint64_t)(attempt + 1));
	}

	if (rc == AS_OK) {
		job.applied++;
	}
	else if (rc == AS_ERR_LOST_CONFLICT) {
		job.lost++; // local copy already newer for every shipped bin
	}
	else if (is_permanent_error(rc)) {
		job.skipped++;
		LOG_W("apply %s - rejected with result %d (skipped)",
				hex(rec.digest.data(), rec.digest.size()).c_str(), rc);
	}
	else {
		job.failed++; // peer re-ships the whole batch later
		LOG_D("apply %s - transient result %d",
				hex(rec.digest.data(), rec.digest.size()).c_str(), rc);
	}
}

void
ApplyJob::finish()
{
	{
		std::lock_guard<std::mutex> g(m);
		finished = true;
	}

	cv.notify_all();
}

void
ApplyJob::wait()
{
	std::unique_lock<std::mutex> g(m);
	cv.wait(g, [this] { return finished; });
}

//------------------------------------------------------------------------------
// Inbound connection: this thread reads frames and queues replies in order;
// an acker thread sends them, waiting for batch jobs to finish.
//

namespace {

struct Reply {
	std::shared_ptr<ApplyJob> job; // batch ack when set
	uint8_t type = 0;
	std::string payload;
};

struct ReplyQueue {
	std::mutex m;
	std::condition_variable cv;
	std::deque<Reply> q;
	bool closed = false;
	size_t max = 64;
};

} // namespace

void
Daemon::connection_main(int fd, std::string from)
{
	set_timeouts(fd, cfg_.peer_timeout_ms * 10);
	set_keepalive(fd);

	LocalClient lc(cfg_.as_host, cfg_.as_port, cfg_.ns);
	PeerState* peer = nullptr;
	bool hello = false;
	std::string peer_name = from;
	auto rq = std::make_shared<ReplyQueue>();

	auto local_epoch = [&]() -> uint64_t {
		Status st;
		return lc.status(st) ? st.epoch : 0;
	};

	std::thread acker([this, fd, rq] {
		while (true) {
			Reply rep;

			{
				std::unique_lock<std::mutex> g(rq->m);
				rq->cv.wait(g, [&] { return ! rq->q.empty() || rq->closed; });

				if (rq->q.empty()) {
					return;
				}

				rep = std::move(rq->q.front());
				rq->q.pop_front();
			}

			rq->cv.notify_all();

			if (rep.job) {
				ApplyJob& j = *rep.job;

				j.wait();

				rstats_.n_batches++;
				rstats_.n_applied += j.applied;
				rstats_.n_lost += j.lost;
				rstats_.n_skipped += j.skipped;
				rstats_.n_failed += j.failed;

				Writer w;

				w.u64le(j.id);
				w.u32le(j.applied);
				w.u32le(j.lost);
				w.u32le(j.skipped);
				w.u32le(j.failed);
				rep.type = F_BATCH_ACK;
				rep.payload = std::move(w.b);
			}

			if (! send_frame(fd, rep.type, rep.payload)) {
				shutdown(fd, SHUT_RDWR); // unblocks the reader

				{
					std::lock_guard<std::mutex> g(rq->m);
					rq->closed = true;
				}

				rq->cv.notify_all(); // remaining jobs still finish in the pool
				return;
			}
		}
	});

	auto reply = [&](Reply rep) -> bool {
		std::unique_lock<std::mutex> g(rq->m);
		rq->cv.wait(g, [&] { return rq->q.size() < rq->max || rq->closed; });

		if (rq->closed) {
			return false;
		}

		rq->q.push_back(std::move(rep));
		g.unlock();
		rq->cv.notify_all();
		return true;
	};

	while (! g_stop.load()) {
		uint8_t type = 0;
		std::string payload;

		if (! recv_frame(fd, type, payload)) {
			break;
		}

		Reader r(payload);
		Writer w;
		bool ok = true;

		switch (type) {
		case F_HELLO: {
			uint8_t version = r.u8();
			uint8_t src = r.u8();
			std::string dc = r.str16();
			std::string ns = r.str16();

			if (! r.ok() || version != PEER_PROTO_VERSION || ns != cfg_.ns ||
					src == 0 || src == local_src_.load()) {
				LOG_E("rejecting hello from %s (dc %s src-id %u ns %s version %u)",
						from.c_str(), dc.c_str(), src, ns.c_str(), version);
				ok = false;
				break;
			}

			uint64_t epoch = local_epoch();

			if (epoch == 0) {
				LOG_W("local node not ready - refusing hello from dc %s", dc.c_str());
				ok = false;
				break;
			}

			peer = peer_by_name(dc);
			peer_name = dc;
			hello = true;

			if (peer == nullptr) {
				LOG_W("hello from unconfigured dc %s (%s) - accepting, safe-lut ignores it",
						dc.c_str(), from.c_str());
			}

			LOG_I("inbound connection from dc %s (%s) src-id %u", dc.c_str(),
					from.c_str(), src);

			w.u8(local_src_.load());
			w.str16(cfg_.dc_name);
			w.u64le(epoch);
			ok = reply({ nullptr, F_HELLO_ACK, w.b });
			break;
		}
		case F_BATCH: {
			if (! hello) {
				ok = false;
				break;
			}

			auto job = std::make_shared<ApplyJob>();

			job->id = r.u64le();

			uint32_t n = r.u32le();

			job->recs.resize(n);

			for (uint32_t i = 0; i < n && r.ok(); i++) {
				decode_record(r, job->recs[i]);
			}

			if (! r.ok()) {
				LOG_E("malformed batch from %s", peer_name.c_str());
				ok = false;
				break;
			}

			apply_pool_.submit(job);
			ok = reply({ job, 0, "" });
			break;
		}
		case F_HEARTBEAT: {
			uint64_t lst = r.u64le();

			if (peer != nullptr && r.ok()) {
				peer->inbound_lst = lst;
			}

			w.u64le(local_epoch());
			ok = reply({ nullptr, F_HB_ACK, w.b });
			break;
		}
		case F_STATS:
			w.str32(stats_json());
			ok = reply({ nullptr, F_STATS_REPLY, w.b });
			break;
		case F_PAUSE: {
			bool on = r.u8() != 0;

			if (paused_.exchange(on) != on) {
				LOG_W("shipping %s by admin request", on ? "PAUSED" : "RESUMED");
			}

			ok = reply({ nullptr, F_PAUSE_ACK, "" });
			break;
		}
		default:
			LOG_E("unknown frame type %u from %s", type, peer_name.c_str());
			ok = false;
			break;
		}

		if (! ok) {
			break;
		}
	}

	{
		std::lock_guard<std::mutex> g(rq->m);
		rq->closed = true;
	}

	rq->cv.notify_all();
	acker.join(); // flushes acks already queued (or gives up on a dead link)

	if (hello) {
		LOG_I("inbound connection from dc %s closed", peer_name.c_str());
	}

	close_fd(fd);
}

//==============================================================================
// Safe-LUT publisher, lag alarm, stats ticker.
//

void
Daemon::publisher_main()
{
	LocalClient lc(cfg_.as_host, cfg_.as_port, cfg_.ns);
	uint64_t last_stats = mono_ms();
	std::unordered_map<std::string, uint64_t> last_alarm;

	while (! g_stop.load()) {
		sleep_ms(cfg_.safe_lut_period_ms);

		Status st;

		if (! lc.status(st)) {
			continue;
		}

		local_now_ms_ = st.now_ms;
		safe_lut_ = st.safe_lut;
		n_tombstones_ = st.n_tombstones;
		n_raided_ = st.n_raided;
		ring_next_ = st.next_seq;
		ring_overwritten_ = st.n_overwritten;

		// Safe point: every DC has every change stamped below it, in both
		// directions - tombstones (records & bins) below it can be dropped.
		uint64_t safe = UINT64_MAX;
		bool known = true;

		for (auto& p : peers_) {
			uint64_t lo = p->lst.load();
			uint64_t li = p->inbound_lst.load();

			if (lo == 0 || li == 0) {
				known = false;
			}

			safe = std::min(safe, std::min(lo, li));
		}

		if (known && safe > st.safe_lut) {
			uint64_t now_safe = 0;

			if (lc.set_safe_lut(safe, now_safe)) {
				safe_lut_ = now_safe;
			}
		}

		// Long disconnect alarm - tombstones are retained until it clears.
		uint64_t now = mono_ms();

		for (auto& p : peers_) {
			uint64_t lst = p->lst.load();
			uint64_t lag = lst == 0 ? 0 : (st.now_ms > lst ? st.now_ms - lst : 0);
			bool alarm = cfg_.lag_alarm_ms != 0 && lag > cfg_.lag_alarm_ms;

			if (alarm && now - last_alarm[p->cfg.name] > 30000) {
				LOG_W("ALARM [%s] shipping lag %lu ms (connected %d) - tombstones are being retained until it recovers",
						p->cfg.name.c_str(), lag, p->connected.load() ? 1 : 0);
				last_alarm[p->cfg.name] = now;
			}
		}

		if (now - last_stats >= cfg_.stats_log_ms) {
			last_stats = now;

			for (auto& p : peers_) {
				uint64_t lst = p->lst.load();

				LOG_I("[%s] connected %d lag-ms %lu shipped-records %lu bins %lu batches %lu recoveries %lu errors %lu | inbound applied %lu lost %lu skipped %lu failed %lu | safe-lut %lu tombstones %lu raided %lu",
						p->cfg.name.c_str(), p->connected.load() ? 1 : 0,
						lst == 0 ? 0 : st.now_ms - std::min(st.now_ms, lst),
						p->n_records_shipped.load(), p->n_bins_shipped.load(),
						p->n_batches.load(), p->n_recoveries.load(),
						p->n_ship_errors.load(), rstats_.n_applied.load(),
						rstats_.n_lost.load(), rstats_.n_skipped.load(),
						rstats_.n_failed.load(), safe_lut_.load(),
						n_tombstones_.load(), n_raided_.load());
			}
		}
	}
}

std::string
Daemon::stats_json()
{
	std::string s;
	char buf[512];

	snprintf(buf, sizeof(buf),
			"{\"dc\":\"%s\",\"namespace\":\"%s\",\"src_id\":%u,\"paused\":%s,"
			"\"local_epoch\":%lu,\"safe_lut\":%lu,\"tombstones\":%lu,\"raided\":%lu,"
			"\"ring_next\":%lu,\"ring_overwritten\":%lu,",
			cfg_.dc_name.c_str(), cfg_.ns.c_str(), local_src_.load(),
			paused_.load() ? "true" : "false", local_epoch_.load(),
			safe_lut_.load(), n_tombstones_.load(), n_raided_.load(),
			ring_next_.load(), ring_overwritten_.load());
	s += buf;

	snprintf(buf, sizeof(buf),
			"\"inbound\":{\"connections\":%lu,\"batches\":%lu,\"applied\":%lu,"
			"\"lost\":%lu,\"skipped\":%lu,\"failed\":%lu},\"peers\":[",
			rstats_.n_connections.load(), rstats_.n_batches.load(),
			rstats_.n_applied.load(), rstats_.n_lost.load(),
			rstats_.n_skipped.load(), rstats_.n_failed.load());
	s += buf;

	bool first = true;

	for (auto& p : peers_) {
		uint64_t now = local_now_ms_.load();
		uint64_t lst = p->lst.load();

		snprintf(buf, sizeof(buf),
				"%s{\"name\":\"%s\",\"connected\":%s,\"recovering\":%s,\"lst\":%lu,"
				"\"lag_ms\":%lu,\"inbound_lst\":%lu,\"remote_epoch\":%lu,\"ring_seq\":%lu,"
				"\"records_shipped\":%lu,\"bins_shipped\":%lu,\"batches\":%lu,"
				"\"recoveries\":%lu,\"ring_gaps\":%lu,\"scan_catchups\":%lu,\"errors\":%lu,"
				"\"skipped_remote\":%lu,\"now_ms\":%lu}",
				first ? "" : ",", p->cfg.name.c_str(),
				p->connected.load() ? "true" : "false",
				p->recovering.load() ? "true" : "false", lst,
				lst != 0 && now > lst ? now - lst : 0,
				p->inbound_lst.load(), p->remote_epoch.load(),
				p->ring_seq.load(), p->n_records_shipped.load(),
				p->n_bins_shipped.load(), p->n_batches.load(),
				p->n_recoveries.load(), p->n_ring_gaps.load(),
				p->n_scan_catchups.load(), p->n_ship_errors.load(), p->n_skipped_remote.load(), now);
		s += buf;
		first = false;
	}

	s += "]}";

	return s;
}

} // namespace cexdr
