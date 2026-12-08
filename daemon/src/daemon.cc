#include "daemon.h"
#include "version.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <climits>
#include <cstdio>
#include <map>
#include <random>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

#include <malloc.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "peer.h"

namespace cexdr {

constexpr int MAX_APPLY_ATTEMPTS = 6;
constexpr size_t ACKED_SLOTS = 1u << 18; // per peer, ~10 MB
// Encoded batches awaiting their acks (on top of max-inflight-batches).
constexpr size_t MAX_INFLIGHT_BYTES = 64u << 20;
constexpr int MAX_READ_RETRIES = 3;
constexpr size_t MAX_LST_MARKS = 1024;
// What a peer answers with (hello-ack, acks) is small.
constexpr uint32_t MAX_FRAME_REPLY = 4u << 20;
// Admin connections allowed on top of max-connections.
constexpr size_t ADMIN_CONNECTIONS = 32;

std::string
b36(uint64_t v)
{
	static const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
	std::string s;

	do {
		s.insert(s.begin(), digits[v % 36]);
		v /= 36;
	} while (v != 0);

	return s;
}

uint64_t
PeerState::eff_lst() const
{
	uint64_t v = lst.load();
	uint64_t h = hold.load();

	if (h != 0 && h < v) {
		v = h;
	}

	uint64_t sh = skip_hold.load();

	if (sh != 0 && sh < v && mono_ms() < skip_hold_until.load()) {
		v = sh;
	}

	return v;
}

Daemon::Daemon(Config cfg) : cfg_(std::move(cfg))
{
	for (const auto& p : cfg_.peers) {
		auto ps = std::make_unique<PeerState>();
		ps->cfg = p;
		peers_.push_back(std::move(ps));
	}

	for (auto& o : owned_) {
		o = false;
	}
}

bool
Daemon::init(std::string& err)
{
	net_.buffer_bytes = cfg_.tcp_buffer_bytes;
	net_.congestion = cfg_.tcp_congestion;

	return tls_.init(cfg_, err);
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
	LOG_I("aerospike-ce-xdr %s starting - dc %s namespace %s local %s:%d listen %s:%d",
			CE_XDR_VERSION, cfg_.dc_name.c_str(), cfg_.ns.c_str(), cfg_.as_host.c_str(),
			cfg_.as_port, cfg_.listen_host.c_str(), cfg_.listen_port);

	start_ms_ = mono_ms();

	// Wait for the local node - we need its src-id and node-id before talking
	// to peers, and the cluster's epoch record.
	{
		LocalClient lc(cfg_.as_host, cfg_.as_port, cfg_.ns);
		Status st;
		ClusterView cv;

		while (! g_stop.load()) {
			if (lc.status(st) && lc.cluster(cv)) {
				break;
			}

			LOG_W("local aerospike %s:%d not ready (or namespace %s not XDR-enabled) - retrying",
					cfg_.as_host.c_str(), cfg_.as_port, cfg_.ns.c_str());
			sleep_ms(1000);
		}

		while (! g_stop.load() && ! check_cluster_epoch(lc, true)) {
			LOG_W("cannot read/create the cluster epoch record - retrying");
			sleep_ms(1000);
		}

		if (g_stop.load()) {
			return 0;
		}

		local_src_ = st.src_id;
		local_epoch_ = st.epoch;
		local_now_ms_ = st.now_ms;
		node_id_ = cv.self;
		refresh_cluster(lc, st.now_ms);

		LOG_I("local node %lx src-id %u epoch %lx ring-next %lu - cluster size %zu masters %u cluster-epoch %lx",
				cv.self, st.src_id, st.epoch, st.next_seq, cv.nodes.size(),
				cv.n_masters, cluster_epoch_.load());

		for (auto& p : peers_) {
			load_checkpoint(p.get(), lc);
		}
	}

	for (const auto& p : peers_) {
		std::string addrs;

		for (const auto& a : p->cfg.addrs) {
			addrs += (addrs.empty() ? "" : ",") + a.host + ":" + std::to_string(a.port);
		}

		LOG_I("peer %s at %s", p->cfg.name.c_str(), addrs.c_str());
	}

	std::string link_mode = ! tls_.enabled() ?
			"PLAINTEXT (set peer-key for WAN links)" :
			std::string("TLS 1.3, ") + (cfg_.peer_keys.empty() ? "certificates" :
					tls_.certs() ? "pre-shared keys + certificates" : "pre-shared keys");

	LOG_I("peer link: %s, compression %s, %u stream(s) per peer, max %u batches in flight, delta %s, apply %s",
			link_mode.c_str(),
			cfg_.compression ? "zstd" : "off", cfg_.peer_streams,
			cfg_.max_inflight_batches, cfg_.delta_ship ? "on" : "off",
			cfg_.apply_direct ? "direct to masters" : "through the local node");

	std::thread receiver, admin, publisher, metrics;
	std::vector<std::thread> shippers;
	int rc = 0;

	try {
		if (cfg_.apply_direct) {
			router_.start(cfg_);
		}

		apply_pool_.start(cfg_, &router_, &rstats_);
		receiver = std::thread([this] { receiver_main(); });

		if (! cfg_.admin_host.empty()) {
			admin = std::thread([this] { admin_main(); });
		}

		publisher = std::thread([this] { publisher_main(); });

		if (! cfg_.metrics_host.empty()) {
			metrics = std::thread([this] { metrics_main(); });
		}

		for (auto& p : peers_) {
			PeerState* ps = p.get();
			shippers.emplace_back([this, ps] { shipper_main(ps); });
		}
	}
	catch (const std::system_error& e) {
		LOG_E("cannot start threads - %s", e.what());
		g_stop = true;
		rc = 1;
	}

	// Blocks here until asked to stop. Then, in this order: whatever makes
	// new work (shippers, publisher, listeners), the inbound connections,
	// and last what those use - the apply pool and the partition map.
	for (auto& t : shippers) {
		t.join();
	}

	for (std::thread* t : { &publisher, &receiver, &metrics, &admin }) {
		if (t->joinable()) {
			t->join();
		}
	}

	stop_connections();
	apply_pool_.stop();
	router_.stop();

	LOG_I("aerospike-ce-xdr stopped");

	return rc;
}

//==============================================================================
// Cluster metadata - records in the _ce_xdr set, shared by every node's
// daemon (one bin per node, so concurrent writers never clobber each other):
//
//   out:<dc>-><peer>  L<node> published LST, T<node> its time, E<node> peer
//                     cluster epoch, R<node> full resync in progress
//   in:<dc><-<peer>   I<node> peer cluster's LST, as received by <node>
//   epoch:<dc>        e - random id, recreated only if the cluster lost data
//

Digest
Daemon::meta_digest(const std::string& id) const
{
	// Synthetic digest - metadata records are addressed by digest only.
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

Digest
Daemon::out_digest(const PeerState* peer) const
{
	return meta_digest("aerospike-ce-xdr-out:" + cfg_.dc_name + "->" + peer->cfg.name);
}

Digest
Daemon::in_digest(const PeerState* peer) const
{
	return meta_digest("aerospike-ce-xdr-in:" + cfg_.dc_name + "<-" + peer->cfg.name);
}

Digest
Daemon::epoch_digest() const
{
	return meta_digest("aerospike-ce-xdr-epoch:" + cfg_.dc_name);
}

namespace {

struct NodeRec {
	bool has_lst = false;
	uint64_t lst = 0;
	uint64_t ts = 0;
	uint64_t repoch = 0;
	bool resync = false;
};

std::map<std::string, NodeRec>
parse_out(const IntBins& bins)
{
	std::map<std::string, NodeRec> m;

	for (const auto& b : bins) {
		if (b.first.size() < 2) {
			continue;
		}

		NodeRec& r = m[b.first.substr(1)];

		switch (b.first[0]) {
		case 'L':
			r.has_lst = true;
			r.lst = (uint64_t)b.second;
			break;
		case 'T':
			r.ts = (uint64_t)b.second;
			break;
		case 'E':
			r.repoch = (uint64_t)b.second;
			break;
		case 'R':
			r.resync = b.second != 0;
			break;
		default:
			break;
		}
	}

	return m;
}

} // namespace

void
Daemon::load_checkpoint(PeerState* peer, LocalClient& lc)
{
	IntBins bins;
	bool found = false;

	while (! g_stop.load()) {
		if (lc.get_ints(out_digest(peer), bins, found)) {
			break;
		}

		LOG_W("[%s] cannot read checkpoint - retrying", peer->cfg.name.c_str());
		sleep_ms(1000);
	}

	auto recs = parse_out(bins);
	std::string me = b36(node_id_.load());
	uint64_t now = local_now_ms_.load();
	auto own = recs.find(me);
	bool have_own = own != recs.end() && own->second.has_lst;

	// Start from the lowest point any node (present, or departed within
	// departed-retain-ms) had reached - covers partitions this node took over
	// while its daemon was down. A brand-new node starts from the others'.
	uint64_t floor = UINT64_MAX;
	bool any = false;

	for (const auto& kv : recs) {
		const NodeRec& r = kv.second;

		if (! r.has_lst) {
			continue;
		}

		if (kv.first != me && r.ts + cfg_.departed_retain_ms < now) {
			continue;
		}

		any = true;
		floor = std::min(floor, r.lst);
	}

	uint64_t lst = any ? floor : 0;

	peer->lst = lst;

	if (have_own) {
		peer->remote_epoch = own->second.repoch;
		peer->resync_all = own->second.resync;
	}

	LOG_I("[%s] checkpoint %s - lst %lu (cluster floor, %zu node records) remote-epoch %lx",
			peer->cfg.name.c_str(), have_own ? "loaded" :
					(any ? "absent - starting from the cluster's" : "absent (full sync)"),
			lst, recs.size(), peer->remote_epoch.load());
}

void
Daemon::checkpoint(PeerState* peer, LocalClient& lc, uint64_t now_ms)
{
	std::string me = b36(node_id_.load());
	int rc = lc.put_ints(out_digest(peer),
			{ { "L" + me, (int64_t)peer->eff_lst() },
			  { "T" + me, (int64_t)now_ms },
			  { "E" + me, (int64_t)peer->remote_epoch.load() },
			  { "R" + me, peer->resync_all.load() ? 1 : 0 } });

	if (rc != AS_OK) {
		LOG_W("[%s] checkpoint write failed - rc %d", peer->cfg.name.c_str(), rc);
	}

	uint64_t rx = peer->inbound_rx.load();

	if (rx != 0) {
		rc = lc.put_ints(in_digest(peer), { { "I" + me, (int64_t)rx } });

		if (rc != AS_OK) {
			LOG_W("[%s] inbound checkpoint write failed - rc %d",
					peer->cfg.name.c_str(), rc);
		}
	}
}

// Lowest published LST over the cluster's nodes, plus nodes that left less
// than retain_ms ago. require_all: a current node without a record makes the
// floor unknown (0).
bool
Daemon::cluster_floor(PeerState* peer, LocalClient& lc, uint64_t now_ms,
		uint64_t retain_ms, bool require_all, uint64_t& floor,
		uint32_t* n_reporting, std::vector<uint64_t>* missing)
{
	IntBins bins;
	bool found = false;

	if (! lc.get_ints(out_digest(peer), bins, found)) {
		return false;
	}

	auto recs = parse_out(bins);
	std::vector<uint64_t> nodes;

	{
		std::lock_guard<std::mutex> g(cluster_lock_);
		nodes = cluster_nodes_;
	}

	uint64_t me = node_id_.load();
	uint64_t f = UINT64_MAX;
	uint32_t n_rep = 0;
	bool complete = true;
	std::unordered_set<std::string> current;

	for (uint64_t n : nodes) {
		std::string id = b36(n);

		current.insert(id);

		auto it = recs.find(id);
		uint64_t v;

		if (n == me) {
			v = peer->eff_lst(); // fresher than our own record
		}
		else if (it != recs.end() && it->second.has_lst) {
			v = it->second.lst;
		}
		else {
			complete = false;

			if (missing != nullptr) {
				missing->push_back(n);
			}

			continue;
		}

		n_rep++;
		f = std::min(f, v);
	}

	for (const auto& kv : recs) {
		if (current.count(kv.first) != 0 || ! kv.second.has_lst) {
			continue;
		}

		if (kv.second.ts + retain_ms >= now_ms) {
			f = std::min(f, kv.second.lst); // departed recently
		}
	}

	if (n_reporting != nullptr) {
		*n_reporting = n_rep;
	}

	floor = (f == UINT64_MAX || (require_all && ! complete)) ? 0 : f;

	return true;
}

// The cluster epoch changes only when the whole cluster lost its data (the
// record is gone) - peers then re-ship everything. A single node restart
// keeps it (replicas).
bool
Daemon::check_cluster_epoch(LocalClient& lc, bool create)
{
	IntBins bins;
	bool found = false;

	if (! lc.get_ints(epoch_digest(), bins, found)) {
		return false;
	}

	uint64_t e = 0;

	for (const auto& b : bins) {
		if (b.first == "e") {
			e = (uint64_t)b.second;
		}
	}

	if (found && e != 0) {
		epoch_missing_ = 0;

		uint64_t old = cluster_epoch_.exchange(e);

		if (old != 0 && old != e) {
			LOG_W("cluster epoch changed %lx -> %lx", old, e);
		}

		return true;
	}

	// Missing - recreate at start, else only once it stays missing (not a
	// transient read during cluster changes).
	if (! create && ++epoch_missing_ < 3) {
		return true;
	}

	std::random_device rd;
	uint64_t ne = ((uint64_t)rd() << 32) ^ rd() ^ (mono_ms() << 1);

	ne &= 0x7FFFFFFFFFFFFFFFULL;

	if (ne == 0) {
		ne = 1;
	}

	int rc = lc.put_ints(epoch_digest(), { { "e", (int64_t)ne } }, true);

	if (rc == AS_ERR_RECORD_EXISTS) {
		return check_cluster_epoch(lc, false); // another node won
	}

	if (rc != AS_OK) {
		return false;
	}

	uint64_t old = cluster_epoch_.exchange(ne);

	epoch_missing_ = 0;
	LOG_W("cluster epoch record %s - new epoch %lx", old == 0 ? "absent" :
			"lost (cluster data loss?)", ne);

	return true;
}

// Picks up the cluster view; partitions this node newly masters are shipped
// by scan from the cluster's floor (their previous master may not have
// shipped its last changes), holding this node's LST there meanwhile.
void
Daemon::refresh_cluster(LocalClient& lc, uint64_t now_ms)
{
	ClusterView cv;

	if (! lc.cluster(cv)) {
		return;
	}

	node_id_ = cv.self;
	cluster_size_ = (uint32_t)cv.nodes.size();
	n_masters_ = cv.n_masters;

	{
		std::lock_guard<std::mutex> g(cluster_lock_);
		cluster_nodes_ = cv.nodes;
	}

	uint64_t old_key = cluster_key_.exchange(cv.key);

	if (old_key != 0 && old_key != cv.key) {
		n_cluster_changes_++;
		LOG_I("cluster changed - key %lx size %zu masters %u", cv.key,
				cv.nodes.size(), cv.n_masters);
	}

	if (! owned_init_) {
		for (uint32_t pid = 0; pid < N_PARTITIONS; pid++) {
			owned_[pid] = cv.masters[pid];
		}

		owned_init_ = true;
		return;
	}

	std::vector<bool> gained(N_PARTITIONS, false);
	uint32_t n_gained = 0;

	for (uint32_t pid = 0; pid < N_PARTITIONS; pid++) {
		bool m = cv.masters[pid];

		if (m && ! owned_[pid].load()) {
			gained[pid] = true;
			n_gained++;
		}

		owned_[pid] = m;
	}

	if (n_gained == 0) {
		return;
	}

	n_partitions_gained_ += n_gained;

	for (auto& p : peers_) {
		uint64_t floor = 0;

		if (! cluster_floor(p.get(), lc, now_ms, cfg_.departed_retain_ms, false,
				floor, nullptr, nullptr)) {
			floor = 0; // unknown - ship those partitions entirely
		}

		std::lock_guard<std::mutex> g(p->gain_lock);
		GainWork& gw = p->gain;

		if (gw.pids.empty()) {
			gw.pids.assign(N_PARTITIONS, false);
		}

		uint32_t added = 0;

		for (uint32_t pid = 0; pid < N_PARTITIONS; pid++) {
			if (gained[pid] && ! gw.pids[pid]) {
				gw.pids[pid] = true;
				added++;
			}
		}

		gw.since = gw.n == 0 ? floor : std::min(gw.since, floor);
		gw.n += added;

		uint64_t h = p->hold.load();

		// hold 0 means "none" - a 0 floor holds at 1 (as low as it gets).
		uint64_t want = std::max<uint64_t>(gw.since, 1);

		p->hold = h == 0 ? want : std::min(h, want);
		p->gain_pending = gw.n;

		LOG_I("[%s] gained %u partitions (cluster key %lx) - shipping them from lut %lu",
				p->cfg.name.c_str(), n_gained, cv.key, gw.since);
	}
}

//==============================================================================
// Shipper - one per peer.
//

// One stream: TCP connect, TLS handshake (server certificate must carry the
// peer's tls-name), HELLO / HELLO_ACK, then compression if both ends agree.
bool
Daemon::open_stream(PeerState* peer, const PeerAddr& a, bool first,
		std::unique_ptr<Conn>& out, uint64_t& remote_epoch)
{
	const char* name = peer->cfg.name.c_str();
	int fd = tcp_connect(a.host, a.port, cfg_.connect_timeout_ms);

	if (fd < 0) {
		return false;
	}

	set_keepalive(fd);
	tune_socket(fd, net_);

	auto c = std::make_unique<Conn>(fd);

	c->set_timeout_ms(cfg_.peer_timeout_ms);
	c->stats = &peer->bytes;
	c->set_max_frame(MAX_FRAME_REPLY);
	// Handshake and hello within the peer timeout in total.
	c->set_deadline(mono_ms() + (uint64_t)cfg_.peer_timeout_ms);

	if (tls_.enabled()) {
		std::string err;

		if (! c->tls_connect(tls_.client(), tls_.psk_for(peer->cfg.name),
				cfg_.tls_name_for(peer->cfg.name), err)) {
			LOG_E("[%s] TLS to %s:%d failed - %s", name, a.host.c_str(), a.port,
					err.c_str());
			return false;
		}
	}

	Writer w;

	w.u8(PEER_PROTO_VERSION);
	w.u8(local_src_.load());
	w.str16(cfg_.dc_name);
	w.str16(cfg_.ns);
	w.u64le(node_id_.load());
	w.u8(cfg_.compression ? FEAT_ZSTD : 0);

	uint8_t type = 0;
	std::string resp;

	if (! c->send_frame(F_HELLO, w.b) || ! c->recv_frame(type, resp) ||
			type != F_HELLO_ACK) {
		if (first) {
			LOG_W("[%s] no hello-ack from %s:%d (peer down, refused us, or runs an older protocol)",
					name, a.host.c_str(), a.port);
		}

		return false;
	}

	Reader r(resp);
	uint8_t remote_src = r.u8();
	std::string remote_dc = r.str16();

	remote_epoch = r.u64le();

	uint64_t remote_node = r.u64le();
	uint8_t feat = r.u8();

	if (! r.ok() || remote_src == 0 || remote_src == local_src_.load()) {
		LOG_E("[%s] bad hello-ack from %s:%d (remote src-id %u, local %u)", name,
				a.host.c_str(), a.port, remote_src, local_src_.load());
		return false;
	}

	if (remote_dc != peer->cfg.name) {
		LOG_E("[%s] %s:%d is dc %s - wrong peer address", name, a.host.c_str(),
				a.port, remote_dc.c_str());
		return false;
	}

	if ((feat & FEAT_ZSTD) != 0 && cfg_.compression &&
			! c->enable_zstd(cfg_.compression_level)) {
		return false;
	}

	if (first) {
		LOG_I("[%s] connected to %s:%d - remote dc %s node %lx src-id %u cluster-epoch %lx%s%s%s%s",
				name, a.host.c_str(), a.port, remote_dc.c_str(), remote_node,
				remote_src, remote_epoch, c->tls() ? " " : "",
				c->tls() ? c->tls_version().c_str() : "",
				! c->tls() ? "" : tls_.psk_for(peer->cfg.name) != nullptr ? " psk" : " cert",
				c->zstd() ? " zstd" : "");
	}

	c->set_deadline(0);
	out = std::move(c);

	return true;
}

bool
Daemon::peer_connect(PeerState* peer, size_t& addr_ix, Link& link,
		uint64_t& remote_epoch)
{
	const PeerAddr& a = peer->cfg.addrs[addr_ix % peer->cfg.addrs.size()];

	link.close();

	// Every stream goes to the same remote daemon.
	for (uint32_t i = 0; i < cfg_.peer_streams; i++) {
		std::unique_ptr<Conn> c;
		uint64_t re = 0;

		if (! open_stream(peer, a, i == 0, c, re)) {
			if (i == 0) {
				link.close();
				addr_ix++; // next remote daemon
				return false;
			}

			LOG_W("[%s] stream %u to %s:%d failed - running with %u", peer->cfg.name.c_str(),
					i, a.host.c_str(), a.port, i);
			break;
		}

		if (i == 0) {
			remote_epoch = re;
			peer->link_tls = c->tls();
			peer->link_zstd = c->zstd();
		}

		link.s.push_back(std::move(c));
	}

	peer->streams = (uint32_t)link.s.size();
	peer->connected = true;
	peer->n_connects++;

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
		// Remote cluster lost its data (its epoch record is new) - re-ship
		// everything we master (LWW makes this idempotent).
		LOG_W("[%s] remote cluster epoch changed (%lx -> %lx) - full resync",
				peer->cfg.name.c_str(), known, epoch);
		peer->lst = 0;
		peer->resync_all = true;
		peer->acked_gen++; // nothing acknowledged before holds any more
		need_recovery = true;
	}

	peer->remote_epoch = epoch;
}

bool
Daemon::heartbeat(PeerState* peer, Link& link, uint64_t& remote_epoch)
{
	Writer w;

	w.u64le(peer->eff_lst());
	w.u64le(peer->cluster_lst.load());

	// Only with no batch in flight - the next frame of every stream is ours.
	// On every stream: the receiver drops one it hears nothing on.
	for (auto& c : link.s) {
		if (! c->send_frame(F_HEARTBEAT, w.b)) {
			return false;
		}
	}

	for (size_t i = 0; i < link.s.size(); i++) {
		uint8_t type = 0;
		std::string resp;

		if (! link.s[i]->recv_frame(type, resp) || type != F_HB_ACK) {
			return false;
		}

		if (i == 0) {
			Reader r(resp);

			remote_epoch = r.u64le();

			if (! r.ok()) {
				return false;
			}
		}
	}

	return true;
}

bool
Daemon::send_batch(PeerState* peer, Link& link, const std::vector<RecMeta>& recs,
		uint64_t gen, std::deque<Inflight>& inflight)
{
	uint64_t id;

	{
		std::lock_guard<std::mutex> g(batch_id_lock_);
		id = ++batch_id_;
	}

	Writer w;
	uint64_t n_bins = 0;

	encode_batch(w, id, recs);

	Inflight f{ id, 0, recs.size(), 0, w.b.size(), gen, {} };

	f.upto.reserve(recs.size());

	for (const auto& r : recs) {
		n_bins += r.bins.size();

		if (r.upto != 0) {
			f.upto.emplace_back(r.digest, r.upto);
		}
	}

	f.n_bins = n_bins;

	size_t ix = link.rr++ % link.s.size();

	f.stream = ix;

	if (! link.s[ix]->send_frame(F_BATCH, w.b)) {
		LOG_W("[%s] batch %lu - send failed (stream %zu)", peer->cfg.name.c_str(), id, ix);
		return false;
	}

	inflight.push_back(std::move(f));

	return true;
}

bool
Daemon::wait_ack(PeerState* peer, Link& link, std::deque<Inflight>& inflight,
		std::vector<Digest>& need_full)
{
	Inflight b = std::move(inflight.front());

	inflight.pop_front();

	uint8_t type = 0;
	std::string resp;

	if (! link.s[b.stream]->recv_frame(type, resp) || type != F_BATCH_ACK) {
		LOG_W("[%s] batch %lu - no ack (transport failure)", peer->cfg.name.c_str(),
				b.id);
		return false;
	}

	Reader r(resp);
	BatchAck ack;

	if (! decode_ack(r, ack) || ack.id != b.id) {
		LOG_W("[%s] batch %lu - bad ack", peer->cfg.name.c_str(), b.id);
		return false;
	}

	LOG_D("[%s] batch %lu - %zu records: applied %u lost %u skipped %u failed %u need-full %zu",
			peer->cfg.name.c_str(), b.id, b.n_recs, ack.applied, ack.lost, ack.skipped,
			ack.failed, ack.need_full.size());

	if (ack.skipped != 0) {
		peer->n_skipped_remote += ack.skipped;
	}

	if (ack.failed != 0) {
		LOG_W("[%s] batch %lu - %u records failed transiently at peer - will retry",
				peer->cfg.name.c_str(), b.id, ack.failed);
		return false;
	}

	need_full.insert(need_full.end(), ack.need_full.begin(), ack.need_full.end());

	// The peer now holds these states (but not those it asked for in full;
	// and nothing is concluded from a batch it refused records of).
	if (! b.upto.empty() && ack.skipped == 0 && b.gen == acked_gen(peer)) {
		std::unordered_set<Digest, DigestHash> nf(ack.need_full.begin(),
				ack.need_full.end());

		if (peer->acked.empty()) {
			peer->acked.resize(ACKED_SLOTS);
		}

		for (const auto& u : b.upto) {
			if (nf.count(u.first) != 0) {
				continue;
			}

			auto& sl = peer->acked[DigestHash()(u.first) % ACKED_SLOTS];

			if (sl.gen == b.gen && sl.d == u.first) {
				sl.upto = std::max(sl.upto, u.second);
			}
			else {
				sl = { u.first, u.second, b.gen };
			}
		}
	}

	peer->n_batches++;
	peer->n_records_shipped += b.n_recs;
	peer->n_bins_shipped += b.n_bins;

	return true;
}

uint64_t
Daemon::acked_gen(PeerState* peer) const
{
	return (peer->acked_gen << 32) ^ n_cluster_changes_.load();
}

// Bins this DC stamped at or after this are possibly not at the peer yet:
// the cluster's floor (every node shipped everything below it), or this
// node's own LST while the floor is unknown.
uint64_t
Daemon::delta_since(PeerState* peer) const
{
	if (! cfg_.delta_ship || peer->resync_all.load()) {
		return 0;
	}

	uint64_t lst = peer->eff_lst();
	uint64_t cl = peer->cluster_lst.load();

	return cl != 0 && cl < lst ? cl : lst;
}

// Ships the records of the given digests. Batches are pipelined (up to
// max-inflight-batches unacknowledged, round-robin over the link's streams)
// to hide WAN round trips; returns only once every batch is acknowledged, so
// callers may then advance the LST. Digests with no local record are
// appended to 'missing' (if given).
//
// Delta (since != 0): a live record goes with only the bins this DC stamped
// at or after 'since' - the peer has the rest (LST). If the peer has no such
// record (expired / evicted / lost there) it answers need-full and the record
// is shipped again in full before this returns.
bool
Daemon::ship_digests(PeerState* peer, Link& link, LocalClient& lc,
		const std::vector<Digest>& digests, bool all_bins, uint64_t since,
		std::vector<Digest>* missing, bool full_round)
{
	const char* name = peer->cfg.name.c_str();
	std::deque<Inflight> inflight;
	size_t inflight_bytes = 0;
	std::vector<Digest> need_full;
	uint8_t local_src = local_src_.load();
	bool delta_ok = cfg_.delta_ship && ! all_bins && since != 0;
	// The generation the floors below are chosen under - an ack is only
	// remembered (acked cache) if it still holds when the ack arrives.
	uint64_t gen = acked_gen(peer);
	// How often a record could not be read; how many a request may ask for
	// (lowered for a node that answers with more than we take).
	std::unordered_map<Digest, int, DigestHash> read_tries;
	size_t max_take = cfg_.batch_records;

	auto ack_one = [&]() {
		inflight_bytes -= std::min(inflight_bytes, inflight.front().bytes);
		return wait_ack(peer, link, inflight, need_full);
	};

	for (size_t i = 0; i < digests.size(); i += cfg_.batch_records) {
		size_t end = std::min(digests.size(), i + cfg_.batch_records);
		std::vector<Digest> todo(digests.begin() + (long)i,
				digests.begin() + (long)end);

		// One batch per answer of the local node. It answers with a few MiB
		// at most (plus one record), so large records take several rounds -
		// and neither side ever holds more than that per batch.
		while (! todo.empty()) {
			// A list can be long (a scan's worth) - a stop does not wait for
			// it. Nothing is concluded from what was sent so far.
			if (g_stop.load()) {
				return false;
			}

			std::vector<RecMeta> metas;
			std::vector<Digest> deferred;
			size_t take = std::min(todo.size(), max_take);

			while (true) {
				std::vector<Digest> req(todo.begin(), todo.begin() + (long)take);

				if (lc.read_meta(req, metas, deferred)) {
					break;
				}

				// A node without response budgets (older server) and large
				// records: ask for fewer at a time.
				if (! lc.too_large() || take == 1) {
					LOG_W("[%s] local read-meta failed", name);
					return false;
				}

				take = (take + 1) / 2;
				max_take = take;
			}

			deferred.insert(deferred.end(), todo.begin() + (long)take, todo.end());

			std::vector<RecMeta> out;
			std::vector<Digest> unreadable;

			for (auto& m : metas) {
				if (m.found == 2) {
					unreadable.push_back(m.digest);
					continue;
				}

				if (m.found != 1) {
					// Gone (expired, truncated, raided - or the partition
					// moved to another node) - nothing to ship from here.
					if (missing != nullptr && m.found == 0) {
						missing->push_back(m.digest);
					}

					continue;
				}

				size_t n_all = m.bins.size();
				std::vector<BinMeta> keep;

				m.upto = 0;

				for (const auto& b : m.bins) {
					m.upto = std::max(m.upto, b.lut);
				}

				if (delta_ok && ! m.cemetery()) {
					uint64_t floor = since;

					if (! peer->acked.empty()) {
						const auto& sl = peer->acked[DigestHash()(m.digest) % ACKED_SLOTS];

						if (sl.gen == gen && sl.d == m.digest && sl.upto >= floor) {
							floor = sl.upto + 1; // the peer acked everything up to there
						}
					}

					size_t top = 0;

					for (size_t k = 0; k < m.bins.size(); k++) {
						if (m.bins[k].lut > m.bins[top].lut) {
							top = k;
						}
					}

					for (size_t k = 0; k < m.bins.size(); k++) {
						const BinMeta& b = m.bins[k];

						if (b.src == local_src && b.lut >= floor) {
							keep.push_back(b);
						}
					}

					// Nothing stamped since (e.g. a touch): the newest bin still
					// carries the record's void-time.
					if (keep.empty() && ! m.bins.empty()) {
						keep.push_back(m.bins[top]);
					}

					m.delta = keep.size() < n_all;
				}
				else {
					// Full state - every bin with its own stamp, whatever its
					// origin (bins the peer has lose there on equal stamps).
					// ship-local-bins-only trades that for bandwidth.
					for (auto& b : m.bins) {
						if (all_bins || ! cfg_.ship_local_bins_only || b.src == local_src) {
							keep.push_back(std::move(b));
						}
					}
				}

				if (keep.empty()) {
					continue;
				}

				if (m.delta) {
					peer->n_delta_records++;
				}

				m.bins = std::move(keep);
				out.push_back(std::move(m));
			}

			if (! out.empty()) {
				while (! inflight.empty() &&
						(inflight.size() >= cfg_.max_inflight_batches ||
								inflight_bytes >= MAX_INFLIGHT_BYTES)) {
					if (! ack_one()) {
						return false;
					}
				}

				if (! send_batch(peer, link, out, gen, inflight)) {
					return false;
				}

				inflight_bytes += inflight.back().bytes;
			}

			if (! unreadable.empty()) {
				// The node could not load these (storage error). Each again a
				// few times - then on without it, loudly: one unreadable
				// record must not stop replication for good.
				bool again = false;

				for (const auto& d : unreadable) {
					if (++read_tries[d] <= MAX_READ_RETRIES) {
						deferred.push_back(d);
						again = true;
					}
					else {
						LOG_E("[%s] local record %s cannot be read - NOT shipped",
								name, hex(d.data(), d.size()).c_str());
						peer->n_read_errors++;
					}
				}

				if (again) {
					sleep_ms(100);
				}
			}
			else if (deferred.size() >= todo.size()) {
				LOG_W("[%s] local read-meta made no progress", name);
				return false;
			}

			todo = std::move(deferred);
		}
	}

	while (! inflight.empty()) {
		if (! ack_one()) {
			return false;
		}
	}

	if (! need_full.empty()) {
		// Full records are never refused - one more round, no further.
		if (full_round) {
			LOG_W("[%s] peer asks for %zu records in full that were sent in full",
					name, need_full.size());
			return false;
		}

		peer->n_need_full += need_full.size();
		LOG_D("[%s] %zu delta records absent at peer - shipping them in full",
				name, need_full.size());

		// A record gone meanwhile (its partition moved) still counts as
		// missing for the caller.
		return ship_digests(peer, link, lc, need_full, all_bins, 0, missing, true);
	}

	return true;
}

// Scans the partitions this node masters (all, or the given subset) for
// records changed after 'since' and ships them - delta records with the bins
// stamped at or after 'delta_floor' (0 - in full).
bool
Daemon::scan_ship(PeerState* peer, Link& link, LocalClient& lc,
		const std::vector<bool>* pids, uint64_t since, uint64_t delta_floor,
		bool all_bins, uint64_t& n_digests, bool& need_recovery)
{
	struct Page {
		uint32_t pid;
		bool resume;
		Digest after;
	};

	uint64_t last_hb = mono_ms();
	uint32_t pid = 0;

	while (pid < N_PARTITIONS && ! g_stop.load()) {
		// Next run of wanted partitions, at most scan-pids-per-request long.
		if (pids != nullptr && ! (*pids)[pid]) {
			pid++;
			continue;
		}

		uint32_t pb = pid;
		uint32_t pe = pb + 1;

		while (pe < N_PARTITIONS && pe - pb < cfg_.scan_pids_per_req &&
				(pids == nullptr || (*pids)[pe])) {
			pe++;
		}

		pid = pe;

		std::vector<ScanPart> parts;

		if (! lc.scan(pb, pe, since, true, parts)) {
			LOG_W("[%s] recovery scan failed at pid %u", peer->cfg.name.c_str(), pb);
			return false;
		}

		std::vector<Digest> digests;
		// Partitions with more matches than one response holds: paged through
		// after the last digest returned - or, if the response was full
		// before their turn, from their start.
		std::vector<Page> pages;

		for (auto& p : parts) {
			if (! p.complete) {
				pages.push_back({ p.pid, ! p.digests.empty(),
						p.digests.empty() ? Digest{} : p.digests.back() });
			}

			digests.insert(digests.end(), p.digests.begin(), p.digests.end());
		}

		n_digests += digests.size();

		if (! ship_digests(peer, link, lc, digests, all_bins, delta_floor, nullptr)) {
			return false;
		}

		for (auto& pg : pages) {
			bool done = false;

			while (! done && ! g_stop.load()) {
				std::vector<ScanPart> more;

				if (! lc.scan(pg.pid, pg.pid + 1, since, true, more,
						pg.resume ? &pg.after : nullptr) || more.size() != 1) {
					LOG_W("[%s] recovery scan failed at pid %u (resume)",
							peer->cfg.name.c_str(), pg.pid);
					return false;
				}

				ScanPart& mp = more[0];

				// A partition asked for alone is at least begun - or the scan
				// is not getting anywhere, and nothing may be taken as done.
				if (! mp.complete && mp.digests.empty()) {
					LOG_W("[%s] recovery scan made no progress at pid %u",
							peer->cfg.name.c_str(), pg.pid);
					return false;
				}

				done = mp.complete;

				if (! mp.digests.empty()) {
					pg.after = mp.digests.back();
					pg.resume = true;
					n_digests += mp.digests.size();

					if (! ship_digests(peer, link, lc, mp.digests, all_bins,
							delta_floor, nullptr)) {
						return false;
					}
				}
			}

			n_scan_pages_++;
		}

		if (mono_ms() - last_hb >= cfg_.heartbeat_ms) {
			uint64_t re = 0;

			if (! heartbeat(peer, link, re)) {
				return false;
			}

			bool restart = false;

			handle_remote_epoch(peer, re, restart);

			if (restart) {
				need_recovery = true;
				return true; // caller restarts from lst 0
			}

			last_hb = mono_ms();
		}
	}

	return ! g_stop.load();
}

bool
Daemon::recover(PeerState* peer, Link& link, LocalClient& lc, uint64_t& seq,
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

	LOG_I("[%s] recovery start - scanning mastered records with lut > %lu (ring-next %lu)%s",
			peer->cfg.name.c_str(), since, st.next_seq,
			all_bins ? " - shipping all bins (peer data loss)" : "");

	bool restart = false;

	// Bins older than this node's LST may still be owed to the peer - by a
	// node whose partitions this one took over (shipped from the cluster's
	// floor, see recover_gain): what goes as a delta here must not claim
	// more than the cluster as a whole has shipped.
	if (! scan_ship(peer, link, lc, nullptr, since,
			std::min(since, delta_since(peer)), all_bins, n_digests, restart)) {
		peer->recovering = false;
		return false;
	}

	if (restart) {
		peer->recovering = false;
		need_recovery = true;
		return true; // restart recovery from lst 0
	}

	seq = st.next_seq;
	epoch = st.epoch;
	local_epoch_ = st.epoch;
	peer->ring_seq = seq;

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

// Ships partitions this node took over from the point every node had reached,
// then releases the LST hold.
bool
Daemon::recover_gain(PeerState* peer, Link& link, LocalClient& lc,
		bool& need_recovery)
{
	GainWork gw;

	{
		std::lock_guard<std::mutex> g(peer->gain_lock);
		gw = std::move(peer->gain);
		peer->gain = GainWork();
	}

	if (gw.n == 0) {
		return true;
	}

	uint64_t n_digests = 0;
	uint64_t t0 = mono_ms();
	bool restart = false;

	LOG_I("[%s] handoff recovery - %u gained partitions from lut %lu",
			peer->cfg.name.c_str(), gw.n, gw.since);

	peer->recovering = true;
	// What the peer acknowledged for these partitions' records says nothing
	// about the bins their previous master stamped.
	peer->acked_gen++;

	bool ok = scan_ship(peer, link, lc, &gw.pids, gw.since,
			std::min(gw.since, delta_since(peer)), peer->resync_all.load(),
			n_digests, restart);

	peer->recovering = false;

	std::lock_guard<std::mutex> g(peer->gain_lock);
	GainWork& cur = peer->gain;

	if (! ok || restart) {
		// Put it back (merged with anything gained meanwhile).
		bool was_empty = cur.n == 0;

		if (cur.pids.empty()) {
			cur.pids.assign(N_PARTITIONS, false);
		}

		for (uint32_t pid = 0; pid < N_PARTITIONS; pid++) {
			if (gw.pids[pid] && ! cur.pids[pid]) {
				cur.pids[pid] = true;
				cur.n++;
			}
		}

		cur.since = was_empty ? gw.since : std::min(cur.since, gw.since);
		peer->gain_pending = cur.n;

		if (restart) {
			need_recovery = true;
		}

		return ok;
	}

	peer->n_gain_recoveries++;

	if (cur.n == 0) {
		peer->hold = 0;
	}
	else {
		peer->hold = std::max<uint64_t>(cur.since, 1);
	}

	peer->gain_pending = cur.n;

	LOG_I("[%s] handoff recovery done - %lu candidate records in %lu ms",
			peer->cfg.name.c_str(), n_digests, mono_ms() - t0);

	return true;
}

void
Daemon::shipper_main(PeerState* peer)
{
	const char* name = peer->cfg.name.c_str();
	LocalClient lc(cfg_.as_host, cfg_.as_port, cfg_.ns);

	Link link;
	bool need_recovery = true; // always catch up from the checkpoint first
	uint64_t seq = 0;
	uint64_t epoch = 0;
	uint64_t backoff = 100;
	uint64_t last_hb = 0;
	uint64_t last_lost_warn = 0;
	uint64_t last_switch_log = 0;
	// (ring next-seq, node time) samples: every change below that seq was
	// made by that time, every later one is stamped after it. So once the
	// ring is shipped up to a mark, the LST may move up to the mark's time.
	std::deque<std::pair<uint64_t, uint64_t>> marks;
	// Spread a cluster's daemons over the remote daemons.
	size_t addr_ix = (size_t)(node_id_.load() % peer->cfg.addrs.size());

	auto drop = [&](const char* why) {
		if (link.up() && ! g_stop.load()) {
			LOG_W("[%s] dropping connection - %s", name, why);
		}

		link.close();
		peer->connected = false;
		peer->streams = 0;
	};

	while (! g_stop.load()) {
		if (paused_.load()) {
			drop("paused");
			sleep_ms(100);
			continue;
		}

		if (! link.up()) {
			uint64_t re = 0;

			if (! peer_connect(peer, addr_ix, link, re)) {
				sleep_ms(backoff);
				backoff = std::min<uint64_t>(backoff * 2, cfg_.reconnect_max_backoff_ms);
				continue;
			}

			backoff = 100;
			handle_remote_epoch(peer, re, need_recovery);
		}

		if (need_recovery) {
			marks.clear(); // recovery sets its own LST and ring position

			if (! recover(peer, link, lc, seq, epoch, need_recovery)) {
				peer->n_ship_errors++;
				drop("recovery failed");
				sleep_ms(1000);
			}

			continue;
		}

		if (peer->gain_pending.load() != 0) {
			if (! recover_gain(peer, link, lc, need_recovery)) {
				peer->n_ship_errors++;
				drop("handoff recovery failed");
				sleep_ms(1000);
			}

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

		if (! marks.empty() && marks.back().first == st.next_seq) {
			marks.back().second = st.now_ms; // nothing written since
		}
		else if (marks.size() < MAX_LST_MARKS) {
			marks.emplace_back(st.next_seq, st.now_ms);
		}
		else {
			marks.back() = { st.next_seq, st.now_ms }; // far behind - coarser
		}

		// Far behind (writes outpace shipping)? A scan ships each changed
		// record once, while the ring would ship every single update.
		uint64_t backlog = st.next_seq > seq ? st.next_seq - seq : 0;

		peer->ring_backlog = backlog;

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

		if (! pr.entries.empty()) {
			// The ring holds the changes this node made as master.
			std::unordered_map<Digest, uint64_t, DigestHash> min_lut;
			std::vector<Digest> digests;

			digests.reserve(pr.entries.size());

			for (const auto& e : pr.entries) {
				auto it = min_lut.find(e.digest);

				if (it == min_lut.end()) {
					min_lut.emplace(e.digest, e.lut);
					digests.push_back(e.digest);
				}
				else if (e.lut < it->second) {
					it->second = e.lut;
				}
			}

			std::vector<Digest> missing;

			if (! ship_digests(peer, link, lc, digests, false, delta_since(peer),
					&missing)) {
				peer->n_ship_errors++;
				drop("ship failed");
				sleep_ms(500);
				continue;
			}

			// Records whose partition moved away before we shipped them: the
			// new master ships them from the cluster floor - keep our
			// published LST below them until it has taken that floor.
			// Ownership as of now - the publisher's view may be a second old.
			ClusterView cv;
			bool fresh = ! missing.empty() && lc.cluster(cv) &&
					cv.masters.size() == N_PARTITIONS;

			for (const auto& d : missing) {
				uint32_t mpid = partition_id(d);

				if (fresh ? cv.masters[mpid] : owned_[mpid].load()) {
					continue; // expired / deleted here - nothing to do
				}

				uint64_t lut = min_lut[d];
				uint64_t now = mono_ms();
				uint64_t sh = peer->skip_hold.load();
				bool active = sh != 0 && now < peer->skip_hold_until.load();

				sh = active ? std::min(sh, lut) : lut;
				peer->skip_hold = std::max<uint64_t>(sh, 1);
				peer->skip_hold_until = now + cfg_.handoff_grace_ms;
				peer->n_handoff_skips++;
			}

			seq = pr.end;
			peer->ring_seq = seq;
		}

		// Advance LST - everything stamped below it is applied at the peer:
		// up to the time of the newest mark the ring is shipped up to. (Not
		// by the stamps shipped - a record written many times a millisecond
		// is stamped ahead of the clock.)
		uint64_t horizon = 0;

		while (! marks.empty() && marks.front().first <= seq) {
			horizon = marks.front().second;
			marks.pop_front();
		}

		if (horizon > cfg_.lst_margin_ms) {
			uint64_t cand = horizon - cfg_.lst_margin_ms;

			if (cand > peer->lst.load()) {
				peer->lst = cand;
			}
		}

		uint64_t now = mono_ms();

		if (now - last_hb >= cfg_.heartbeat_ms) {
			uint64_t re = 0;

			if (! heartbeat(peer, link, re)) {
				peer->n_ship_errors++;
				drop("heartbeat failed");
				continue;
			}

			handle_remote_epoch(peer, re, need_recovery);
			last_hb = now;
		}

		if (pr.entries.empty()) {
			sleep_ms(cfg_.pull_interval_ms);
		}
	}

	link.close();
	peer->connected = false;
	peer->streams = 0;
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

		if (! cfg_.allowed((struct sockaddr*)&sa)) {
			static uint64_t last_warn = 0;

			rstats_.n_rejected_addr++;

			if (mono_ms() - last_warn > 10000) {
				LOG_W("rejecting connection from %s - not in peer-allow", host);
				last_warn = mono_ms();
			}

			close_fd(fd);
			continue;
		}

		if (! conn_slot(cfg_.max_connections)) {
			static uint64_t last_limit_warn = 0;

			rstats_.n_rejected_limit++;

			if (mono_ms() - last_limit_warn > 10000) {
				LOG_W("rejecting connection from %s - %u connections open (max-connections)",
						host, cfg_.max_connections);
				last_limit_warn = mono_ms();
			}

			close_fd(fd);
			continue;
		}

		rstats_.n_connections++;

		std::string from(host);

		try {
			std::thread([this, fd, from] {
				connection_main(fd, from);
				conn_release();
			}).detach();
		}
		catch (const std::system_error& e) {
			LOG_E("cannot start a thread for the connection from %s - %s", host,
					e.what());
			conn_release();
			close_fd(fd);
		}
	}

	close_fd(lfd);
}

//------------------------------------------------------------------------------
// Inbound connections - each runs in a detached thread. A thread holds a slot
// (conn_slot .. conn_release) and registers its connection while it serves
// it, so a stop can unblock every one of them and wait until they are gone.
//

bool
Daemon::conn_slot(size_t limit)
{
	std::lock_guard<std::mutex> g(conns_lock_);

	if (n_conn_threads_ >= limit) {
		return false;
	}

	n_conn_threads_++;

	return true;
}

// The thread's last touch of the daemon.
void
Daemon::conn_release()
{
	std::lock_guard<std::mutex> g(conns_lock_);

	n_conn_threads_--;
	conns_cv_.notify_all();
}

bool
Daemon::conn_begin(InConn* ic)
{
	std::lock_guard<std::mutex> g(conns_lock_);

	if (g_stop.load()) {
		return false;
	}

	ic->last_rx = mono_ms();
	conns_.insert(ic);

	return true;
}

void
Daemon::conn_end(InConn* ic)
{
	std::lock_guard<std::mutex> g(conns_lock_);

	conns_.erase(ic);
}

void
Daemon::stop_connections()
{
	std::unique_lock<std::mutex> g(conns_lock_);

	while (n_conn_threads_ != 0) {
		for (InConn* ic : conns_) {
			ic->conn->shutdown(); // whatever it waits for on the link fails
		}

		conns_cv_.wait_for(g, std::chrono::milliseconds(100));
	}
}

// Longest silence on an inbound peer connection (0 - none connected). Every
// stream of a healthy link carries a heartbeat a second.
uint64_t
Daemon::inbound_max_idle_ms()
{
	std::lock_guard<std::mutex> g(conns_lock_);
	uint64_t now = mono_ms();
	uint64_t idle = 0;

	for (const InConn* ic : conns_) {
		uint64_t rx = ic->last_rx.load();

		if (ic->peer.load() && now > rx) {
			idle = std::max(idle, now - rx);
		}
	}

	return idle;
}

//------------------------------------------------------------------------------
// Apply pool - shared by all inbound connections. Every worker owns a local
// connection. Batches are applied concurrently (LWW makes the order of
// application irrelevant); each connection acknowledges them in order.
//

// A worker's connections: the local node, plus one per master node it
// applied on directly (by router node index).
struct ApplyPool::Worker {
	std::unique_ptr<LocalClient> local;
	std::vector<std::unique_ptr<LocalClient>> direct;
	std::vector<uint64_t> retry_at; // mono ms - direct node unreachable until
};

void
ApplyPool::start(const Config& cfg, const Router* router, ReceiverStats* stats)
{
	cfg_ = &cfg;
	router_ = router;
	stats_ = stats;

	for (uint32_t i = 0; i < cfg.apply_threads; i++) {
		threads_.emplace_back([this, &cfg] {
			Worker w;

			w.local.reset(new LocalClient(cfg.as_host, cfg.as_port, cfg.ns));
			worker(w);
		});
	}
}

void
ApplyPool::stop()
{
	cv_.notify_all();

	for (auto& t : threads_) {
		if (t.joinable()) {
			t.join();
		}
	}

	threads_.clear();

	std::lock_guard<std::mutex> g(lock_);

	jobs_.clear(); // never finished - nobody waits for them any more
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

size_t
ApplyPool::queued()
{
	std::lock_guard<std::mutex> g(lock_);
	return jobs_.size();
}

void
ApplyPool::worker(Worker& w)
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
			// Nobody waits for the result (connection gone, or stopping):
			// the sender ships it again - not applied, so what a dead link
			// left behind does not keep the pool from live ones.
			if (job->cancelled() || g_stop.load()) {
				job->failed++;
				job->abandoned++;
				stats_->n_abandoned++;
				continue;
			}

			apply_one(w, *job, job->recs[i]);
		}

		if (job->done.fetch_add(to - from) + (to - from) == job->recs.size()) {
			job->finish();
		}
	}
}

void
ApplyPool::apply_one(Worker& w, ApplyJob& job, const RecMeta& rec)
{
	int rc = ERR_NET;

	for (int attempt = 0; attempt < MAX_APPLY_ATTEMPTS; attempt++) {
		// The partition's master if known (saves the proxy hop through the
		// local node), else - or if it is unreachable - the local node.
		LocalClient* lc = w.local.get();
		int ix = cfg_->apply_direct && router_ != nullptr ?
				router_->owner(partition_id(rec.digest)) : -1;

		if (ix >= 0) {
			if ((size_t)ix >= w.direct.size()) {
				w.direct.resize((size_t)ix + 1);
				w.retry_at.resize((size_t)ix + 1, 0);
			}

			Router::Endpoint ep;
			auto& d = w.direct[(size_t)ix];

			if (! router_->endpoint(ix, ep)) {
				d.reset(); // that node left the cluster
				ix = -1;
			}
			else if (mono_ms() < w.retry_at[(size_t)ix]) {
				ix = -1;
			}
			else {
				if (! d || d->host() != ep.host || d->port() != ep.port) {
					d.reset(new LocalClient(ep.host, ep.port, cfg_->ns, 5000));
				}

				lc = d.get();
			}
		}

		rc = lc->xdr_write(rec);

		if (ix >= 0) {
			if (rc == ERR_NET) {
				// Master unreachable from here - local node (proxies) for a while.
				w.retry_at[(size_t)ix] = mono_ms() + 5000;
				stats_->n_direct_fallback++;
				rc = w.local->xdr_write(rec);
				ix = -1;
			}
		}

		if (rc != ERR_NET) {
			(ix >= 0 ? stats_->n_direct : stats_->n_local)++;
		}

		if (rc == AS_OK || rc == AS_ERR_LOST_CONFLICT || is_permanent_error(rc) ||
				(rc == AS_ERR_NOT_FOUND && rec.delta)) {
			break;
		}

		if (g_stop.load() || job.cancelled()) {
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
	else if (rc == AS_ERR_NOT_FOUND && rec.delta) {
		// Delta for a record we don't have - the sender ships it in full.
		std::lock_guard<std::mutex> g(job.nf_lock);
		job.need_full.push_back(rec.digest);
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

bool
ApplyJob::wait()
{
	std::unique_lock<std::mutex> g(m);

	while (! finished) {
		if (cancelled() || g_stop.load()) {
			return false;
		}

		cv.wait_for(g, std::chrono::milliseconds(100));
	}

	return true;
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
	bool zstd_after = false; // compress what follows this frame
};

struct ReplyQueue {
	std::mutex m;
	std::condition_variable cv;
	std::deque<Reply> q;
	bool closed = false; // no more replies are queued
	bool done = false;   // the acker is gone
	size_t max = 64;
};

} // namespace

void
Daemon::connection_main(int fd, std::string from)
{
	set_keepalive(fd);
	tune_socket(fd, net_);

	auto conn = std::make_shared<Conn>(fd);
	InConn ic;

	ic.conn = conn.get();
	conn->set_timeout_ms(cfg_.peer_timeout_ms);
	conn->stats = &rstats_.bytes;
	// Until the other end has said who it is: small frames only, and all of
	// it (TLS handshake, hello) within the peer timeout - a connection that
	// says nothing, or trickles bytes, does not hold a thread for long.
	conn->set_max_frame(MAX_FRAME_UNAUTH);
	conn->set_deadline(mono_ms() + (uint64_t)cfg_.peer_timeout_ms);

	if (! conn_begin(&ic)) {
		return; // stopping
	}

	// Unregistered before anything of the connection is destroyed.
	struct Registered {
		Daemon* d;
		InConn* ic;
		~Registered() { d->conn_end(ic); }
	} registered{ this, &ic };

	if (tls_.enabled()) {
		std::string err;

		if (! conn->tls_accept(tls_.server(), err)) {
			static std::atomic<uint64_t> last_warn{ 0 };
			uint64_t now = mono_ms();

			rstats_.n_rejected_tls++;

			if (now - last_warn.load() > 10000) {
				last_warn = now;
				LOG_W("rejecting connection from %s - TLS: %s", from.c_str(), err.c_str());
			}

			return;
		}
	}

	// Idle links carry a heartbeat every heartbeat-ms, on every stream.
	conn->set_timeout_ms(cfg_.peer_timeout_ms * 10);

	LocalClient lc(cfg_.as_host, cfg_.as_port, cfg_.ns);
	PeerState* peer = nullptr;
	bool hello = false;
	uint8_t version = PEER_PROTO_VERSION;
	std::string peer_name = from;
	auto rq = std::make_shared<ReplyQueue>();
	// Set once nobody reads this connection's acks any more - its batches
	// still queued are then not applied (the sender ships them again).
	auto cancel = std::make_shared<std::atomic<bool>>(false);

	// The cluster epoch - 0 while the local node is not up.
	auto local_epoch = [&]() -> uint64_t {
		Status st;
		return lc.status(st) ? cluster_epoch_.load() : 0;
	};

	std::thread acker;

	try {
		acker = std::thread([this, conn, rq, cancel, &version] {
			bool failed = false;

			while (true) {
				Reply rep;

				{
					std::unique_lock<std::mutex> g(rq->m);
					rq->cv.wait(g, [&] { return ! rq->q.empty() || rq->closed; });

					if (rq->q.empty()) {
						break;
					}

					rep = std::move(rq->q.front());
					rq->q.pop_front();
				}

				rq->cv.notify_all();

				if (rep.job) {
					ApplyJob& j = *rep.job;

					if (! j.wait()) {
						failed = true; // the reader is gone, or we are stopping
						break;
					}

					rstats_.n_batches++;
					rstats_.n_applied += j.applied;
					rstats_.n_lost += j.lost;
					rstats_.n_skipped += j.skipped;
					rstats_.n_failed += j.failed - j.abandoned;
					rstats_.n_need_full += j.need_full.size();

					BatchAck a;
					Writer w;

					a.id = j.id;
					a.applied = j.applied;
					a.lost = j.lost;
					a.skipped = j.skipped;
					a.failed = j.failed;
					a.need_full = std::move(j.need_full);
					encode_ack(w, version, a);
					rep.type = F_BATCH_ACK;
					rep.payload = std::move(w.b);
				}

				if (! conn->send_frame(rep.type, rep.payload) ||
						(rep.zstd_after &&
								! conn->enable_zstd_send(cfg_.compression_level))) {
					failed = true;
					break;
				}
			}

			if (failed) {
				*cancel = true;
				conn->shutdown(); // unblocks the reader
			}

			std::lock_guard<std::mutex> g(rq->m);

			rq->closed = true;
			rq->done = true;
			rq->q.clear();
			rq->cv.notify_all();
		});
	}
	catch (const std::system_error& e) {
		LOG_E("cannot start a thread for the connection from %s - %s", from.c_str(),
				e.what());
		return;
	}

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

		if (! conn->recv_frame(type, payload)) {
			break;
		}

		ic.last_rx = mono_ms();

		Reader r(payload);
		Writer w;
		bool ok = true;

		switch (type) {
		case F_HELLO: {
			uint8_t v = r.u8();
			uint8_t src = r.u8();
			std::string dc = r.str16();
			std::string ns = r.str16();
			uint64_t remote_node = r.u64le();
			uint8_t feat = v >= 3 ? r.u8() : 0;

			if (hello || ! r.ok() || v < PEER_PROTO_MIN || v > PEER_PROTO_VERSION ||
					ns != cfg_.ns || src == 0 || src == local_src_.load()) {
				rstats_.n_rejected_hello++;
				LOG_E("rejecting hello from %s (dc %s src-id %u ns %s version %u)",
						from.c_str(), dc.c_str(), src, ns.c_str(), v);
				ok = false;
				break;
			}

			peer = peer_by_name(dc);

			if (peer == nullptr) {
				rstats_.n_rejected_hello++;
				LOG_E("rejecting hello from %s - dc %s is not a configured peer",
						from.c_str(), dc.c_str());
				ok = false;
				break;
			}

			// The link must be authenticated as the DC it claims to be: by
			// that DC pair's key if it has one, else by its certificate.
			if (conn->tls()) {
				std::string psk_dc = conn->psk_dc();
				bool auth_ok;

				if (cfg_.keys_for(dc) != nullptr) {
					auth_ok = psk_dc == dc;
				}
				else {
					auth_ok = psk_dc.empty() && conn->peer_cert_matches(cfg_.tls_name_for(dc));
				}

				if (! auth_ok) {
					rstats_.n_rejected_tls++;
					LOG_E("rejecting hello from %s - link is not authenticated as dc %s (%s)",
							from.c_str(), dc.c_str(),
							! psk_dc.empty() ? ("key of dc " + psk_dc).c_str() :
							cfg_.keys_for(dc) != nullptr ? "no peer-key" :
							("certificate " + conn->peer_cert_subject()).c_str());
					ok = false;
					break;
				}
			}

			uint64_t epoch = local_epoch();

			if (epoch == 0) {
				LOG_W("local node not ready - refusing hello from dc %s", dc.c_str());
				ok = false;
				break;
			}

			bool zstd = (feat & FEAT_ZSTD) != 0 && cfg_.compression;

			// The sender compresses only after reading the ack.
			if (zstd && ! conn->enable_zstd_recv()) {
				ok = false;
				break;
			}

			version = v;
			peer_name = dc;
			hello = true;
			ic.peer = true;
			rstats_.n_active++;
			// It is who it says - batches of any size, for as long as it likes.
			conn->set_max_frame(MAX_FRAME);
			conn->set_deadline(0);

			LOG_D("inbound connection from dc %s node %lx (%s) src-id %u v%u%s%s%s",
					dc.c_str(), remote_node, from.c_str(), src, v,
					conn->tls() ? " " : "", conn->tls() ? conn->tls_version().c_str() : "",
					zstd ? " zstd" : "");

			w.u8(local_src_.load());
			w.str16(cfg_.dc_name);
			w.u64le(epoch);
			w.u64le(node_id_.load());
			w.u8(zstd ? FEAT_ZSTD : 0); // ignored by v2 senders

			Reply rep;

			rep.type = F_HELLO_ACK;
			rep.payload = std::move(w.b);
			rep.zstd_after = zstd;
			ok = reply(std::move(rep));
			break;
		}
		case F_BATCH: {
			if (! hello) {
				ok = false;
				break;
			}

			auto job = std::make_shared<ApplyJob>();

			if (! decode_batch(r, version, job->id, job->recs)) {
				LOG_E("malformed batch from %s", peer_name.c_str());
				ok = false;
				break;
			}

			job->cancel = cancel;
			apply_pool_.submit(job);
			ok = reply({ job, 0, "", false });
			break;
		}
		case F_HEARTBEAT: {
			if (! hello) {
				ok = false;
				break;
			}

			r.u64le(); // sending node's own lst (informational)

			uint64_t cluster_lst = r.u64le();

			// The sending cluster's floor only ever rises - keep the max.
			if (peer != nullptr && r.ok() && cluster_lst != 0) {
				uint64_t cur = peer->inbound_rx.load();

				while (cluster_lst > cur &&
						! peer->inbound_rx.compare_exchange_weak(cur, cluster_lst)) {
				}
			}

			w.u64le(local_epoch());
			ok = reply({ nullptr, F_HB_ACK, w.b, false });
			break;
		}
		case F_STATS:
		case F_PAUSE:
			// Admin on the peer port only on plaintext links (compatibility);
			// with TLS use admin-listen.
			if (tls_.enabled() || hello) {
				LOG_E("admin request on the peer port from %s refused (use admin-listen)",
						from.c_str());
				ok = false;
				break;
			}

			// One request each peer timeout keeps such a connection.
			conn->set_deadline(mono_ms() + (uint64_t)cfg_.peer_timeout_ms);

			if (type == F_STATS) {
				w.str32(stats_json());
				ok = reply({ nullptr, F_STATS_REPLY, w.b, false });
			}
			else {
				bool on = r.u8() != 0;

				if (paused_.exchange(on) != on) {
					LOG_W("shipping %s by admin request", on ? "PAUSED" : "RESUMED");
				}

				ok = reply({ nullptr, F_PAUSE_ACK, "", false });
			}
			break;
		default:
			LOG_E("unknown frame type %u from %s", type, peer_name.c_str());
			ok = false;
			break;
		}

		if (! ok) {
			break;
		}
	}

	*cancel = true;

	{
		std::unique_lock<std::mutex> g(rq->m);

		rq->closed = true;
		rq->cv.notify_all();
		// Replies that are ready still go out - but not for long to a peer
		// that does not read them.
		rq->cv.wait_for(g, std::chrono::milliseconds(cfg_.peer_timeout_ms),
				[&] { return rq->done; });
	}

	conn->shutdown();
	acker.join();

	if (hello) {
		rstats_.n_active--;
		LOG_D("inbound connection from dc %s closed", peer_name.c_str());
	}
}

//------------------------------------------------------------------------------
// Admin port - STATS / PAUSE (plaintext; bind it to loopback or a management
// network).
//

void
Daemon::admin_conn(int fd)
{
	Conn c(fd);
	InConn ic;

	ic.conn = &c;
	c.set_timeout_ms(30000);
	c.set_max_frame(MAX_FRAME_UNAUTH);

	if (! conn_begin(&ic)) {
		return; // stopping
	}

	struct Registered {
		Daemon* d;
		InConn* ic;
		~Registered() { d->conn_end(ic); }
	} registered{ this, &ic };

	while (! g_stop.load()) {
		uint8_t type = 0;
		std::string payload;

		if (! c.recv_frame(type, payload)) {
			return;
		}

		Reader r(payload);
		Writer w;

		if (type == F_STATS) {
			w.str32(stats_json());

			if (! c.send_frame(F_STATS_REPLY, w.b)) {
				return;
			}
		}
		else if (type == F_PAUSE) {
			bool on = r.u8() != 0;

			if (paused_.exchange(on) != on) {
				LOG_W("shipping %s by admin request", on ? "PAUSED" : "RESUMED");
			}

			if (! c.send_frame(F_PAUSE_ACK, "")) {
				return;
			}
		}
		else {
			return;
		}
	}
}

void
Daemon::admin_main()
{
	int lfd = -1;

	while (! g_stop.load()) {
		lfd = tcp_listen(cfg_.admin_host, cfg_.admin_port);

		if (lfd >= 0) {
			break;
		}

		LOG_W("cannot listen for admin on %s:%d - retrying", cfg_.admin_host.c_str(),
				cfg_.admin_port);
		sleep_ms(5000);
	}

	LOG_I("admin on %s:%d", cfg_.admin_host.c_str(), cfg_.admin_port);

	while (! g_stop.load()) {
		struct pollfd pfd = { lfd, POLLIN, 0 };

		if (poll(&pfd, 1, 200) != 1) {
			continue;
		}

		int fd = accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);

		if (fd < 0) {
			continue;
		}

		if (! conn_slot(cfg_.max_connections + ADMIN_CONNECTIONS)) {
			close_fd(fd);
			continue;
		}

		try {
			std::thread([this, fd] {
				admin_conn(fd);
				conn_release();
			}).detach();
		}
		catch (const std::system_error& e) {
			LOG_E("cannot start a thread for an admin connection - %s", e.what());
			conn_release();
			close_fd(fd);
		}
	}

	close_fd(lfd);
}

//==============================================================================
// Publisher - cluster view, checkpoints, safe-LUT, lag alarm, stats ticker.
//

void
Daemon::publisher_main()
{
	LocalClient lc(cfg_.as_host, cfg_.as_port, cfg_.ns);
	uint64_t last_stats = mono_ms();
	uint64_t last_cleanup = 0;
	std::unordered_map<std::string, uint64_t> last_alarm;

	auto alarm_due = [&](const std::string& what) {
		uint64_t now = mono_ms();

		if (now - last_alarm[what] > 30000) {
			last_alarm[what] = now;
			return true;
		}

		return false;
	};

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
		n_objects_ = st.n_objects;
		ring_next_ = st.next_seq;
		ring_overwritten_ = st.n_overwritten;

		// Ownership first, so a hold is published with this round's
		// checkpoint.
		refresh_cluster(lc, st.now_ms);
		check_cluster_epoch(lc, false);

		for (auto& p : peers_) {
			checkpoint(p.get(), lc, st.now_ms);
		}

		// Safe point: every DC has every change stamped below it, in both
		// directions - tombstones (records & bins) below it can be dropped.
		// Outbound: the lowest LST any node of this cluster published.
		// Inbound: the lowest LST of the peer cluster, as it told us.
		uint64_t safe = UINT64_MAX;
		bool known = true;

		for (auto& p : peers_) {
			uint64_t floor = 0;
			uint32_t n_rep = 0;
			std::vector<uint64_t> missing;

			if (! cluster_floor(p.get(), lc, st.now_ms, cfg_.departed_safe_grace_ms,
					true, floor, &n_rep, &missing)) {
				known = false;
				continue;
			}

			p->cluster_lst = floor;
			p->nodes_reporting = n_rep;

			if (! missing.empty() && alarm_due("missing:" + p->cfg.name)) {
				std::string ids;

				for (uint64_t n : missing) {
					char b[24];
					snprintf(b, sizeof(b), "%s%lx", ids.empty() ? "" : ",", n);
					ids += b;
				}

				LOG_W("ALARM [%s] cluster node(s) %s publish no aerospike-ce-xdr progress (daemon not running?) - tombstones are being retained",
						p->cfg.name.c_str(), ids.c_str());
			}

			IntBins bins;
			bool found = false;

			if (lc.get_ints(in_digest(p.get()), bins, found)) {
				uint64_t in = p->inbound_rx.load();

				for (const auto& b : bins) {
					if (! b.first.empty() && b.first[0] == 'I') {
						in = std::max(in, (uint64_t)b.second);
					}
				}

				if (in > p->inbound_lst.load()) {
					p->inbound_lst = in;
				}
			}

			uint64_t in = p->inbound_lst.load();

			if (floor == 0 || in == 0) {
				known = false;
			}

			safe = std::min(safe, std::min(floor, in));
		}

		if (known && safe != UINT64_MAX && safe > st.safe_lut) {
			uint64_t now_safe = 0;

			if (lc.set_safe_lut(safe, now_safe)) {
				safe_lut_ = now_safe;
			}
		}

		// Forget nodes that left long ago.
		uint64_t now = mono_ms();

		if (now - last_cleanup > 60000) {
			last_cleanup = now;

#ifdef __GLIBC__
			// Memory freed after a burst (large batches, a recovery) goes
			// back to the system instead of staying in the allocator's
			// arenas - the resident size follows what is actually in use.
			malloc_trim(0);
#endif

			std::vector<uint64_t> nodes;

			{
				std::lock_guard<std::mutex> g(cluster_lock_);
				nodes = cluster_nodes_;
			}

			std::unordered_set<std::string> current;

			for (uint64_t n : nodes) {
				current.insert(b36(n));
			}

			for (auto& p : peers_) {
				IntBins bins;
				bool found = false;

				if (! lc.get_ints(out_digest(p.get()), bins, found) || ! found) {
					continue;
				}

				std::vector<std::string> drop;

				for (const auto& kv : parse_out(bins)) {
					if (current.count(kv.first) == 0 &&
							kv.second.ts + cfg_.departed_retain_ms < st.now_ms) {
						for (const char* k : { "L", "T", "E", "R" }) {
							drop.push_back(k + kv.first);
						}
					}
				}

				if (! drop.empty()) {
					LOG_I("[%s] forgetting %zu departed node(s)", p->cfg.name.c_str(),
							drop.size() / 4);
					lc.put_ints(out_digest(p.get()), {}, false, drop);
				}
			}
		}

		// Long disconnect alarm - tombstones are retained until it clears.
		for (auto& p : peers_) {
			uint64_t lst = p->eff_lst();
			uint64_t lag = lst == 0 ? 0 : (st.now_ms > lst ? st.now_ms - lst : 0);
			bool alarm = cfg_.lag_alarm_ms != 0 && lag > cfg_.lag_alarm_ms;

			if (alarm && alarm_due("lag:" + p->cfg.name)) {
				LOG_W("ALARM [%s] shipping lag %lu ms (connected %d) - tombstones are being retained until it recovers",
						p->cfg.name.c_str(), lag, p->connected.load() ? 1 : 0);
			}
		}

		if (now - last_stats >= cfg_.stats_log_ms) {
			last_stats = now;

			for (auto& p : peers_) {
				uint64_t lst = p->eff_lst();

				LOG_I("[%s] connected %d lag-ms %lu shipped-records %lu bins %lu batches %lu recoveries %lu/%lu errors %lu | inbound applied %lu lost %lu skipped %lu failed %lu | cluster %u nodes, %u reporting, masters %u | safe-lut %lu tombstones %lu raided %lu",
						p->cfg.name.c_str(), p->connected.load() ? 1 : 0,
						lst == 0 ? 0 : st.now_ms - std::min(st.now_ms, lst),
						p->n_records_shipped.load(), p->n_bins_shipped.load(),
						p->n_batches.load(), p->n_recoveries.load(),
						p->n_gain_recoveries.load(),
						p->n_ship_errors.load(), rstats_.n_applied.load(),
						rstats_.n_lost.load(), rstats_.n_skipped.load(),
						rstats_.n_failed.load(), cluster_size_.load(),
						p->nodes_reporting.load(), n_masters_.load(),
						safe_lut_.load(), n_tombstones_.load(), n_raided_.load());
			}
		}
	}

	for (auto& p : peers_) {
		checkpoint(p.get(), lc, local_now_ms_.load());
	}
}

std::string
Daemon::stats_json()
{
	std::string s;
	char buf[2048];
	uint64_t now = local_now_ms_.load();

	snprintf(buf, sizeof(buf),
			"\"dc\":\"%s\",\"namespace\":\"%s\",\"src_id\":%u,\"paused\":%s,"
			"\"node_id\":\"%lx\",\"cluster_size\":%u,\"cluster_key\":\"%lx\","
			"\"cluster_epoch\":\"%lx\",\"masters\":%u,\"cluster_changes\":%lu,"
			"\"partitions_gained\":%lu,\"scan_paged_partitions\":%lu,"
			"\"local_epoch\":%lu,\"safe_lut\":%lu,\"tombstones\":%lu,\"raided\":%lu,"
			"\"objects\":%lu,\"ring_next\":%lu,\"ring_overwritten\":%lu,",
			cfg_.dc_name.c_str(), cfg_.ns.c_str(), local_src_.load(),
			paused_.load() ? "true" : "false", node_id_.load(),
			cluster_size_.load(), cluster_key_.load(), cluster_epoch_.load(),
			n_masters_.load(), n_cluster_changes_.load(),
			n_partitions_gained_.load(), n_scan_pages_.load(), local_epoch_.load(),
			safe_lut_.load(), n_tombstones_.load(), n_raided_.load(),
			n_objects_.load(), ring_next_.load(), ring_overwritten_.load());
	s += "{\"version\":\"" CE_XDR_VERSION "\",";
	s += buf;

	snprintf(buf, sizeof(buf),
			"\"link\":{\"tls\":%s,\"psk\":%s,\"certs\":%s,\"compression\":%s,\"streams\":%u,"
			"\"delta\":%s,\"apply_direct\":%s,\"router_nodes\":%u,"
			"\"router_mapped\":%u},",
			tls_.enabled() ? "true" : "false", cfg_.peer_keys.empty() ? "false" : "true",
			tls_.certs() ? "true" : "false", cfg_.compression ? "true" : "false",
			cfg_.peer_streams, cfg_.delta_ship ? "true" : "false",
			cfg_.apply_direct ? "true" : "false", router_.n_nodes(), router_.n_mapped());
	s += buf;

	snprintf(buf, sizeof(buf),
			"\"inbound\":{\"connections\":%lu,\"active\":%lu,\"batches\":%lu,"
			"\"applied\":%lu,\"lost\":%lu,\"skipped\":%lu,\"failed\":%lu,"
			"\"need_full\":%lu,\"direct\":%lu,\"local\":%lu,\"direct_fallback\":%lu,"
			"\"rejected_addr\":%lu,\"rejected_tls\":%lu,\"rejected_hello\":%lu,"
			"\"rejected_limit\":%lu,\"max_idle_ms\":%lu,\"abandoned\":%lu,"
			"\"wire_bytes\":%lu,\"raw_bytes\":%lu},\"peers\":[",
			rstats_.n_connections.load(), rstats_.n_active.load(),
			rstats_.n_batches.load(), rstats_.n_applied.load(),
			rstats_.n_lost.load(), rstats_.n_skipped.load(), rstats_.n_failed.load(),
			rstats_.n_need_full.load(), rstats_.n_direct.load(), rstats_.n_local.load(),
			rstats_.n_direct_fallback.load(), rstats_.n_rejected_addr.load(),
			rstats_.n_rejected_tls.load(), rstats_.n_rejected_hello.load(),
			rstats_.n_rejected_limit.load(), inbound_max_idle_ms(),
			rstats_.n_abandoned.load(),
			rstats_.bytes.wire_in.load(), rstats_.bytes.raw_in.load());
	s += buf;

	bool first = true;

	for (auto& p : peers_) {
		uint64_t lst = p->eff_lst();

		snprintf(buf, sizeof(buf),
				"%s{\"name\":\"%s\",\"connected\":%s,\"recovering\":%s,\"lst\":%lu,"
				"\"lag_ms\":%lu,\"own_lst\":%lu,\"hold\":%lu,\"gain_pending\":%u,"
				"\"cluster_lst\":%lu,\"nodes_reporting\":%u,"
				"\"inbound_lst\":%lu,\"remote_epoch\":%lu,\"ring_seq\":%lu,"
				"\"ring_backlog\":%lu,"
				"\"records_shipped\":%lu,\"bins_shipped\":%lu,\"batches\":%lu,"
				"\"recoveries\":%lu,\"gain_recoveries\":%lu,\"handoff_skips\":%lu,"
				"\"ring_gaps\":%lu,\"scan_catchups\":%lu,\"errors\":%lu,"
				"\"skipped_remote\":%lu,\"connects\":%lu,\"streams\":%u,"
				"\"tls\":%s,\"auth\":\"%s\",\"zstd\":%s,\"delta_records\":%lu,\"need_full\":%lu,"
				"\"read_errors\":%lu,"
				"\"wire_bytes_out\":%lu,\"raw_bytes_out\":%lu,"
				"\"wire_bytes_in\":%lu,\"raw_bytes_in\":%lu,\"now_ms\":%lu}",
				first ? "" : ",", p->cfg.name.c_str(),
				p->connected.load() ? "true" : "false",
				p->recovering.load() ? "true" : "false", lst,
				lst != 0 && now > lst ? now - lst : 0, p->lst.load(),
				p->hold.load(), p->gain_pending.load(), p->cluster_lst.load(),
				p->nodes_reporting.load(),
				p->inbound_lst.load(), p->remote_epoch.load(),
				p->ring_seq.load(), p->ring_backlog.load(),
				p->n_records_shipped.load(),
				p->n_bins_shipped.load(), p->n_batches.load(),
				p->n_recoveries.load(), p->n_gain_recoveries.load(),
				p->n_handoff_skips.load(), p->n_ring_gaps.load(),
				p->n_scan_catchups.load(), p->n_ship_errors.load(),
				p->n_skipped_remote.load(), p->n_connects.load(), p->streams.load(),
				p->link_tls.load() ? "true" : "false",
				! tls_.enabled() ? "none" : tls_.psk_for(p->cfg.name) != nullptr ? "psk" : "cert",
				p->link_zstd.load() ? "true" : "false", p->n_delta_records.load(),
				p->n_need_full.load(), p->n_read_errors.load(),
				p->bytes.wire_out.load(), p->bytes.raw_out.load(),
				p->bytes.wire_in.load(), p->bytes.raw_in.load(), now);
		s += buf;
		first = false;
	}

	s += "]}";

	return s;
}

//==============================================================================
// Prometheus metrics - text exposition format 0.0.4 on GET /metrics.
//

namespace {

struct Prom {
	std::string out;
	std::string base; // common labels, e.g. dc="dc1",namespace="test",node="..."
	std::unordered_set<std::string> declared;

	void head(const std::string& name, const char* type, const char* help) {
		if (declared.insert(name).second) {
			out += "# HELP aerospike_ce_xdr_" + name + " " + help + "\n";
			out += "# TYPE aerospike_ce_xdr_" + name + " " + type + "\n";
		}
	}

	void val(const std::string& name, const char* type, const char* help,
			double v, const std::string& extra = "") {
		head(name, type, help);

		char b[64];

		snprintf(b, sizeof(b), "%.17g", v);
		out += "aerospike_ce_xdr_" + name + "{" + base +
				(extra.empty() ? "" : "," + extra) + "} " + b + "\n";
	}
};

} // namespace

std::string
Daemon::metrics_text()
{
	Prom m;
	char node[24];

	snprintf(node, sizeof(node), "%lx", node_id_.load());
	m.base = "dc=\"" + cfg_.dc_name + "\",namespace=\"" + cfg_.ns +
			"\",node=\"" + node + "\"";

	uint64_t now = local_now_ms_.load();
	uint64_t safe = safe_lut_.load();

	m.val("up", "gauge", "1 while the daemon runs", 1);
	m.val("build_info", "gauge", "Daemon version (label version)", 1,
			"version=\"" CE_XDR_VERSION "\"");
	m.val("uptime_seconds", "gauge", "Daemon uptime",
			(double)(mono_ms() - start_ms_.load()) / 1000.0);
	m.val("paused", "gauge", "1 if shipping is paused by admin request",
			paused_.load() ? 1 : 0);
	m.val("src_id", "gauge", "This DC's src-id", local_src_.load());
	m.val("cluster_size", "gauge", "Nodes in the local cluster", cluster_size_.load());
	m.val("master_partitions", "gauge",
			"Partitions this node currently masters (ships)", n_masters_.load());
	m.val("cluster_changes_total", "counter", "Local cluster key changes seen",
			(double)n_cluster_changes_.load());
	m.val("partitions_gained_total", "counter",
			"Partitions taken over from other nodes (handoff recovery)",
			(double)n_partitions_gained_.load());
	m.val("safe_lut_lag_seconds", "gauge",
			"Age of the safe point - tombstones younger than this are retained",
			safe == 0 || now < safe ? 0 : (double)(now - safe) / 1000.0);
	m.val("tombstones", "gauge", "Tombstones in the namespace on this node",
			(double)n_tombstones_.load());
	m.val("tombstones_raided_total", "counter",
			"Tombstones dropped by the tomb raider on this node",
			(double)n_raided_.load());
	m.val("objects", "gauge", "Records (incl. tombstones) on this node",
			(double)n_objects_.load());
	m.val("ring_writes_total", "counter",
			"Changes recorded in this node's change ring", (double)ring_next_.load());
	m.val("ring_overwritten_total", "counter",
			"Change ring entries overwritten (scan recovery covers them)",
			(double)ring_overwritten_.load());

	m.val("inbound_connections", "gauge", "Inbound peer connections",
			(double)rstats_.n_active.load());
	m.val("inbound_batches_total", "counter", "Batches applied from peers",
			(double)rstats_.n_batches.load());
	m.val("inbound_records_total", "counter",
			"Records received from peers, by outcome",
			(double)rstats_.n_applied.load(), "result=\"applied\"");
	m.val("inbound_records_total", "counter", "",
			(double)rstats_.n_lost.load(), "result=\"lost_conflict\"");
	m.val("inbound_records_total", "counter", "",
			(double)rstats_.n_skipped.load(), "result=\"rejected\"");
	m.val("inbound_records_total", "counter", "",
			(double)rstats_.n_failed.load(), "result=\"retry\"");
	m.val("inbound_records_total", "counter", "",
			(double)rstats_.n_abandoned.load(), "result=\"abandoned\"");
	m.val("apply_queue_batches", "gauge", "Batches waiting in the apply pool",
			(double)apply_pool_.queued());
	m.val("inbound_need_full_total", "counter",
			"Delta records absent here - the sender re-ships them in full",
			(double)rstats_.n_need_full.load());
	m.val("apply_route_total", "counter",
			"Received records applied, by route (direct - on the partition's master)",
			(double)rstats_.n_direct.load(), "route=\"direct\"");
	m.val("apply_route_total", "counter", "",
			(double)rstats_.n_local.load(), "route=\"local\"");
	m.val("apply_direct_fallbacks_total", "counter",
			"Direct applies that fell back to the local node (master unreachable)",
			(double)rstats_.n_direct_fallback.load());
	m.val("router_mapped_partitions", "gauge",
			"Partitions with a known master in the partition map",
			(double)router_.n_mapped());
	m.val("inbound_rejected_total", "counter",
			"Inbound connections refused, by reason",
			(double)rstats_.n_rejected_addr.load(), "reason=\"peer_allow\"");
	m.val("inbound_rejected_total", "counter", "",
			(double)rstats_.n_rejected_tls.load(), "reason=\"tls\"");
	m.val("inbound_rejected_total", "counter", "",
			(double)rstats_.n_rejected_hello.load(), "reason=\"hello\"");
	m.val("inbound_rejected_total", "counter", "",
			(double)rstats_.n_rejected_limit.load(), "reason=\"limit\"");
	m.val("inbound_max_idle_seconds", "gauge",
			"Longest silence on an inbound peer connection (heartbeats come every second)",
			(double)inbound_max_idle_ms() / 1000.0);
	m.val("inbound_bytes_total", "counter",
			"Inbound peer link bytes (wire - as received, raw - decompressed)",
			(double)rstats_.bytes.wire_in.load(), "kind=\"wire\"");
	m.val("inbound_bytes_total", "counter", "",
			(double)rstats_.bytes.raw_in.load(), "kind=\"raw\"");
	m.val("tls_enabled", "gauge", "1 if peer links use TLS", tls_.enabled() ? 1 : 0);

	for (auto& p : peers_) {
		std::string l = "peer=\"" + p->cfg.name + "\"";
		uint64_t lst = p->eff_lst();
		uint64_t clst = p->cluster_lst.load();
		uint64_t in = p->inbound_lst.load();

		auto age = [now](uint64_t t) {
			return t == 0 || now < t ? 0.0 : (double)(now - t) / 1000.0;
		};

		m.val("peer_connected", "gauge", "1 if connected to the peer DC",
				p->connected.load() ? 1 : 0, l);
		m.val("peer_recovering", "gauge", "1 during a recovery / handoff scan",
				p->recovering.load() ? 1 : 0, l);
		m.val("peer_lag_seconds", "gauge",
				"Shipping lag of this node (now - published LST)", age(lst), l);
		m.val("peer_cluster_lag_seconds", "gauge",
				"Shipping lag of the slowest node of this cluster", age(clst), l);
		m.val("peer_inbound_lag_seconds", "gauge",
				"Lag of the peer cluster shipping to us, as it reports", age(in), l);
		m.val("peer_nodes_reporting", "gauge",
				"Local cluster nodes publishing progress (should equal cluster_size)",
				p->nodes_reporting.load(), l);
		m.val("peer_handoff_pending_partitions", "gauge",
				"Taken-over partitions not yet shipped", p->gain_pending.load(), l);
		m.val("peer_ring_backlog", "gauge", "Change ring entries not yet shipped",
				(double)p->ring_backlog.load(), l);
		m.val("peer_records_shipped_total", "counter", "Records shipped",
				(double)p->n_records_shipped.load(), l);
		m.val("peer_bins_shipped_total", "counter", "Bins shipped",
				(double)p->n_bins_shipped.load(), l);
		m.val("peer_batches_total", "counter", "Batches acknowledged",
				(double)p->n_batches.load(), l);
		m.val("peer_recoveries_total", "counter", "Scan recoveries",
				(double)p->n_recoveries.load(), l + ",kind=\"lst\"");
		m.val("peer_recoveries_total", "counter", "",
				(double)p->n_gain_recoveries.load(), l + ",kind=\"handoff\"");
		m.val("peer_scan_catchups_total", "counter",
				"Switches to scan because the ring backlog was too large",
				(double)p->n_scan_catchups.load(), l);
		m.val("peer_ring_gaps_total", "counter",
				"Change ring overflowed before shipping", (double)p->n_ring_gaps.load(), l);
		m.val("peer_handoff_skips_total", "counter",
				"Changes left to a partition's new master",
				(double)p->n_handoff_skips.load(), l);
		m.val("peer_errors_total", "counter", "Link / shipping failures",
				(double)p->n_ship_errors.load(), l);
		m.val("peer_rejected_total", "counter",
				"Records the peer rejected permanently (see its log)",
				(double)p->n_skipped_remote.load(), l);
		m.val("peer_read_errors_total", "counter",
				"Local records that could not be read, so were not shipped (see the log)",
				(double)p->n_read_errors.load(), l);
		m.val("peer_connects_total", "counter", "Successful connects to the peer",
				(double)p->n_connects.load(), l);
		m.val("peer_streams", "gauge", "Connected streams to the peer",
				p->streams.load(), l);
		m.val("peer_link_tls", "gauge", "1 if the link to the peer is TLS",
				p->link_tls.load() ? 1 : 0, l);
		m.val("peer_link_compressed", "gauge", "1 if the link to the peer is zstd-compressed",
				p->link_zstd.load() ? 1 : 0, l);
		m.val("peer_bytes_total", "counter",
				"Outbound link bytes (wire - as sent, raw - before compression)",
				(double)p->bytes.wire_out.load(), l + ",dir=\"out\",kind=\"wire\"");
		m.val("peer_bytes_total", "counter", "",
				(double)p->bytes.raw_out.load(), l + ",dir=\"out\",kind=\"raw\"");
		m.val("peer_bytes_total", "counter", "",
				(double)p->bytes.wire_in.load(), l + ",dir=\"in\",kind=\"wire\"");
		m.val("peer_bytes_total", "counter", "",
				(double)p->bytes.raw_in.load(), l + ",dir=\"in\",kind=\"raw\"");
		{
			uint64_t wo = p->bytes.wire_out.load();
			m.val("peer_compression_ratio", "gauge",
					"Outbound raw / wire bytes (1 - uncompressed)",
					wo == 0 ? 1.0 : (double)p->bytes.raw_out.load() / (double)wo, l);
		}
		m.val("peer_delta_records_total", "counter",
				"Records shipped with only their changed bins",
				(double)p->n_delta_records.load(), l);
		m.val("peer_need_full_total", "counter",
				"Delta records the peer lacked - re-shipped in full",
				(double)p->n_need_full.load(), l);
		m.val("peer_full_resync", "gauge",
				"1 while re-shipping everything (peer cluster lost its data)",
				p->resync_all.load() ? 1 : 0, l);
	}

	return m.out;
}

void
Daemon::metrics_main()
{
	int lfd = -1;

	while (! g_stop.load()) {
		lfd = tcp_listen(cfg_.metrics_host, cfg_.metrics_port);

		if (lfd >= 0) {
			break;
		}

		LOG_W("cannot listen for metrics on %s:%d - retrying",
				cfg_.metrics_host.c_str(), cfg_.metrics_port);
		sleep_ms(5000);
	}

	LOG_I("metrics on http://%s:%d/metrics", cfg_.metrics_host.c_str(),
			cfg_.metrics_port);

	while (! g_stop.load()) {
		struct pollfd pfd = { lfd, POLLIN, 0 };

		if (poll(&pfd, 1, 200) != 1) {
			continue;
		}

		int fd = accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);

		if (fd < 0) {
			continue;
		}

		set_timeouts(fd, 2000);

		std::string req;
		char buf[2048];

		while (req.find("\r\n\r\n") == std::string::npos && req.size() < 8192) {
			ssize_t n = recv(fd, buf, sizeof(buf), 0);

			if (n <= 0) {
				break;
			}

			req.append(buf, (size_t)n);
		}

		std::string body;
		const char* status = "200 OK";
		const char* ctype = "text/plain; version=0.0.4; charset=utf-8";

		if (req.compare(0, 13, "GET /metrics ") == 0 ||
				req.compare(0, 14, "GET /metrics? ") == 0 ||
				req.compare(0, 13, "GET /metrics?") == 0) {
			body = metrics_text();
		}
		else if (req.compare(0, 6, "GET / ") == 0) {
			body = "aerospike-ce-xdr - see /metrics\n";
		}
		else if (req.compare(0, 12, "GET /health ") == 0) {
			body = "ok\n";
		}
		else {
			status = "404 Not Found";
			body = "not found\n";
		}

		std::string resp = std::string("HTTP/1.1 ") + status +
				"\r\nContent-Type: " + ctype +
				"\r\nContent-Length: " + std::to_string(body.size()) +
				"\r\nConnection: close\r\n\r\n" + body;

		send_all(fd, resp.data(), resp.size());
		close_fd(fd);
	}

	close_fd(lfd);
}

} // namespace cexdr
