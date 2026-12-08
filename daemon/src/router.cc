#include "router.h"

#include <array>
#include <cstdlib>
#include <iterator>
#include <map>
#include <memory>

#include "asclient.h"
#include "config.h"

namespace cexdr {

bool
base64_decode(const std::string& in, std::string& out)
{
	static const std::array<int8_t, 256> t = [] {
		std::array<int8_t, 256> a{};
		const char* abc =
				"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

		a.fill(-1);

		for (int i = 0; i < 64; i++) {
			a[(uint8_t)abc[i]] = (int8_t)i;
		}

		return a;
	}();

	out.clear();
	out.reserve(in.size() * 3 / 4);

	uint32_t acc = 0;
	int bits = 0;

	for (char c : in) {
		if (c == '=') {
			break;
		}

		int8_t v = t[(uint8_t)c];

		if (v < 0) {
			return false;
		}

		acc = (acc << 6) | (uint32_t)v;
		bits += 6;

		if (bits >= 8) {
			bits -= 8;
			out.push_back((char)((acc >> bits) & 0xff));
		}
	}

	return true;
}

// gen,port,[[NODEID,tls-name,[addr[:port],...]],...]
bool
parse_peers_clear_std(const std::string& v, std::vector<Router::Endpoint>& out)
{
	out.clear();

	size_t c1 = v.find(',');
	size_t c2 = c1 == std::string::npos ? c1 : v.find(',', c1 + 1);

	if (c2 == std::string::npos) {
		return false;
	}

	int def_port = atoi(v.substr(c1 + 1, c2 - c1 - 1).c_str());
	size_t i = c2 + 1;
	auto peek = [&]() { return i < v.size() ? v[i] : '\0'; };

	if (peek() != '[') {
		return false;
	}

	i++;

	while (peek() == '[') {
		i++;

		size_t e = v.find(',', i);

		if (e == std::string::npos) {
			return false;
		}

		uint64_t node = strtoull(v.substr(i, e - i).c_str(), nullptr, 16);

		i = v.find(',', e + 1); // skip tls-name

		if (i == std::string::npos || v[i + 1] != '[') {
			return false;
		}

		i += 2;

		bool got = false;

		while (peek() != ']' && peek() != '\0') {
			std::string host;
			int port = def_port;

			if (peek() == '[') { // [ipv6]
				size_t r = v.find(']', i);

				if (r == std::string::npos) {
					return false;
				}

				host = v.substr(i + 1, r - i - 1);
				i = r + 1;
			}
			else {
				size_t s = i;

				while (peek() != ',' && peek() != ']' && peek() != ':' && peek() != '\0') {
					i++;
				}

				host = v.substr(s, i - s);
			}

			if (peek() == ':') {
				size_t s = ++i;

				while (peek() >= '0' && peek() <= '9') {
					i++;
				}

				port = atoi(v.substr(s, i - s).c_str());
			}

			if (! got && ! host.empty()) {
				out.push_back({ host, port, node }); // first address of the node
				got = true;
			}

			if (peek() == ',') {
				i++;
			}
		}

		if (peek() != ']') {
			return false;
		}

		i++; // addresses

		if (peek() != ']') {
			return false;
		}

		i++; // node

		if (peek() == ',') {
			i++;
		}
	}

	return peek() == ']';
}

bool
parse_replicas_master(const std::string& v, const std::string& ns,
		uint32_t& regime, std::vector<bool>& pids)
{
	size_t at = 0;

	while (at < v.size()) {
		size_t semi = v.find(';', at);
		std::string one = v.substr(at, semi == std::string::npos ? std::string::npos :
				semi - at);

		at = semi == std::string::npos ? v.size() : semi + 1;

		size_t colon = one.find(':');

		if (colon == std::string::npos || one.compare(0, colon, ns) != 0 ||
				colon != ns.size()) {
			continue;
		}

		size_t c1 = one.find(',', colon + 1);
		size_t c2 = c1 == std::string::npos ? c1 : one.find(',', c1 + 1);

		if (c2 == std::string::npos) {
			return false;
		}

		regime = (uint32_t)strtoul(one.substr(colon + 1, c1 - colon - 1).c_str(),
				nullptr, 10);

		size_t c3 = one.find(',', c2 + 1);
		std::string bm;

		if (! base64_decode(one.substr(c2 + 1, c3 == std::string::npos ?
				std::string::npos : c3 - c2 - 1), bm) || bm.size() < N_PARTITIONS / 8) {
			return false;
		}

		pids.assign(N_PARTITIONS, false);

		for (uint32_t pid = 0; pid < N_PARTITIONS; pid++) {
			pids[pid] = ((uint8_t)bm[pid >> 3] & (0x80 >> (pid & 7))) != 0;
		}

		return true;
	}

	return false;
}

Router::~Router()
{
	stop();
}

void
Router::start(const Config& cfg)
{
	cfg_ = &cfg;

	for (auto& o : owner_) {
		o = -1;
	}

	thread_ = std::thread([this] { main_loop(); });
}

void
Router::stop()
{
	stop_ = true;

	if (thread_.joinable()) {
		thread_.join();
	}
}

bool
Router::endpoint(int ix, Endpoint& ep) const
{
	std::lock_guard<std::mutex> g(lock_);

	if (ix < 0 || (size_t)ix >= nodes_.size() || nodes_[(size_t)ix].node == 0) {
		return false; // unknown, or that node left the cluster
	}

	ep = nodes_[(size_t)ix];
	return true;
}

int
Router::index_of(uint64_t node, const std::string& host, int port)
{
	std::lock_guard<std::mutex> g(lock_);
	int free_ix = -1;

	for (size_t i = 0; i < nodes_.size(); i++) {
		if (nodes_[i].node == node) {
			nodes_[i].host = host;
			nodes_[i].port = port;
			return (int)i;
		}

		if (nodes_[i].node == 0 && free_ix < 0) {
			free_ix = (int)i;
		}
	}

	// The slot of a node that left is used again - the table stays as small
	// as the cluster, however often its nodes are replaced.
	if (free_ix >= 0) {
		nodes_[(size_t)free_ix] = { host, port, node };
		return free_ix;
	}

	if (nodes_.size() >= 1024) {
		return -1;
	}

	nodes_.push_back({ host, port, node });

	return (int)nodes_.size() - 1;
}

// Frees the slots of nodes that are no longer in the cluster (after the
// partition map stopped pointing at them).
void
Router::retire(const std::vector<Endpoint>& current)
{
	std::lock_guard<std::mutex> g(lock_);
	uint32_t n = 0;

	for (auto& nd : nodes_) {
		bool found = false;

		for (const auto& ep : current) {
			if (ep.node == nd.node) {
				found = true;
				break;
			}
		}

		if (! found) {
			nd = Endpoint(); // node 0 - free
		}

		n += nd.node != 0 ? 1 : 0;
	}

	n_nodes_ = n;
}

void
Router::main_loop()
{
	uint64_t last_warn = 0;

	while (! stop_.load() && ! g_stop.load()) {
		if (! refresh() && mono_ms() - last_warn > 60000) {
			LOG_W("partition map refresh failed - applying through the local node");
			last_warn = mono_ms();
		}

		for (int i = 0; i < 10 && ! stop_.load() && ! g_stop.load(); i++) {
			sleep_ms(100);
		}
	}
}

bool
Router::refresh()
{
	static thread_local std::map<uint64_t, std::unique_ptr<LocalClient>> clients;

	auto client = [&](const Endpoint& ep) -> LocalClient& {
		auto& c = clients[ep.node];

		if (! c || c->host() != ep.host || c->port() != ep.port) {
			c.reset(new LocalClient(ep.host, ep.port, cfg_->ns, 2000));
		}

		return *c;
	};

	Endpoint self{ cfg_->as_host, cfg_->as_port, 0 };
	std::vector<std::pair<std::string, std::string>> kv;
	std::vector<Endpoint> peers;
	bool peers_ok = false;

	{
		static thread_local LocalClient lc(cfg_->as_host, cfg_->as_port, cfg_->ns, 2000);

		if (! lc.info({ "node", "peers-clear-std" }, kv)) {
			return false;
		}
	}

	for (const auto& p : kv) {
		if (p.first == "node") {
			self.node = strtoull(p.second.c_str(), nullptr, 16);
		}
		else if (p.first == "peers-clear-std") {
			peers_ok = parse_peers_clear_std(p.second, peers);
		}
	}

	if (self.node == 0) {
		return false;
	}

	self_ = index_of(self.node, self.host, self.port);

	std::vector<Endpoint> all = peers;

	all.push_back(self);

	std::vector<int> best(N_PARTITIONS, -1);
	std::vector<uint32_t> best_regime(N_PARTITIONS, 0);
	bool ok = true;

	for (const auto& ep : all) {
		int ix = index_of(ep.node, ep.host, ep.port);

		if (ix < 0) {
			continue;
		}

		LocalClient& c = client(ep);

		if (! c.info({ "replicas:max=1" }, kv) || kv.empty()) {
			ok = false;
			continue;
		}

		uint32_t regime = 0;
		std::vector<bool> pids;

		if (! parse_replicas_master(kv[0].second, cfg_->ns, regime, pids)) {
			ok = false;
			continue;
		}

		for (uint32_t pid = 0; pid < N_PARTITIONS; pid++) {
			if (pids[pid] && (best[pid] < 0 || regime > best_regime[pid])) {
				best[pid] = ix;
				best_regime[pid] = regime;
			}
		}
	}

	uint32_t mapped = 0;

	for (uint32_t pid = 0; pid < N_PARTITIONS; pid++) {
		owner_[pid].store(best[pid], std::memory_order_relaxed);
		mapped += best[pid] >= 0 ? 1 : 0;
	}

	n_mapped_ = mapped;
	n_refreshes_++;

	if (! peers_ok) {
		return false; // the node list is incomplete - nobody is retired by it
	}

	// Nodes that left: their slots and our connections to them.
	retire(all);

	for (auto it = clients.begin(); it != clients.end(); ) {
		bool found = false;

		for (const auto& ep : all) {
			if (ep.node == it->first) {
				found = true;
				break;
			}
		}

		it = found ? std::next(it) : clients.erase(it);
	}

	return ok;
}

} // namespace cexdr
