// aerospike-ce-xdr - minimal client for the local (patched CE) Aerospike node:
//  - type-5 XDR control commands (PULL / READ_META / SCAN / SET_SAFE_LUT /
//    STATUS / CLUSTER), loopback only,
//  - XDR writes (as_msg with INFO1_XDR and per-op LUT stamps),
//  - plain reads / writes of integer bins for the shared metadata records in
//    the _ce_xdr set (the node proxies them to the partition's master).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "util.h"

namespace cexdr {

// Must match the server (as/include/base/xdr_ext.h).
constexpr uint8_t XDR_CMD_PULL = 1;
constexpr uint8_t XDR_CMD_READ_META = 2;
constexpr uint8_t XDR_CMD_SCAN = 3;
constexpr uint8_t XDR_CMD_SET_SAFE_LUT = 4;
constexpr uint8_t XDR_CMD_STATUS = 5;
constexpr uint8_t XDR_CMD_CLUSTER = 6;

constexpr uint8_t FIELD_NAMESPACE = 0;
constexpr uint8_t FIELD_SET = 1;
constexpr uint8_t FIELD_KEY = 2;
constexpr uint8_t FIELD_DIGEST = 4;
constexpr uint8_t FIELD_XDR_CMD = 250;
constexpr uint8_t FIELD_XDR_VOID_TIME = 251;

constexpr uint8_t PROTO_TYPE_INFO = 1;
constexpr uint8_t PROTO_TYPE_AS_MSG = 3;
constexpr uint8_t PROTO_TYPE_INTERNAL_XDR = 5;

constexpr uint8_t INFO1_READ = 1 << 0;
constexpr uint8_t INFO1_GET_ALL = 1 << 1;
constexpr uint8_t INFO1_XDR = 1 << 4;
constexpr uint8_t INFO2_WRITE = 1 << 0;
constexpr uint8_t INFO2_CREATE_ONLY = 1 << 5;

constexpr uint8_t OP_WRITE = 2;
constexpr uint8_t PARTICLE_NULL = 0;
constexpr uint8_t PARTICLE_INTEGER = 1;

constexpr uint32_t TTL_DONT_UPDATE = 0xFFFFFFFE;

constexpr uint8_t XDR_WRITE_F_DELTA = 0x01; // field 251 flags
// READ_META / SCAN request flag: the response may stop early (see below).
constexpr uint8_t XDR_REQ_F_BUDGET = 0x01;

constexpr int AS_OK = 0;
constexpr int AS_ERR_NOT_FOUND = 2;
constexpr int AS_ERR_RECORD_EXISTS = 5;
constexpr int AS_ERR_TIMEOUT = 9;
constexpr int AS_ERR_KEY_BUSY = 14;
constexpr int AS_ERR_DEVICE_OVERLOAD = 18;
constexpr int AS_ERR_FORBIDDEN = 22;
constexpr int AS_ERR_LOST_CONFLICT = 28;
constexpr int ERR_NET = -1; // local transport failure

// Results that retrying cannot fix - the record is skipped (and logged).
inline bool
is_permanent_error(int rc)
{
	switch (rc) {
	case 4:  // AS_ERR_PARAMETER
	case 12: // AS_ERR_INCOMPATIBLE_TYPE
	case 13: // AS_ERR_RECORD_TOO_BIG
	case 21: // AS_ERR_BIN_NAME
	case 22: // AS_ERR_FORBIDDEN
		return true;
	default:
		return false;
	}
}

constexpr const char* FLOOR_BIN = "__xdr_floor__";
constexpr const char* META_SET = "_ce_xdr";

constexpr int STAMP_SRC_SHIFT = 56;
constexpr uint64_t STAMP_LUT_MASK = 0xFFFFFFFFFFULL;

struct BinMeta {
	std::string name;
	uint64_t lut = 0;
	uint8_t src = 0;
	bool tomb = false;
	uint8_t ptype = 0;
	std::string value; // client wire format
};

struct RecMeta {
	Digest digest{};
	uint8_t found = 0; // 0 - absent, 1 - present, 2 - read error
	uint64_t rec_lut = 0;
	uint32_t void_time = 0;
	uint16_t gen = 0;
	uint8_t flags = 0; // bit0 - bin cemetery, bit1 - last write was XDR
	// Shipped with only the bins changed since the peer's LST: the receiver
	// refuses it (AS_ERR_NOT_FOUND) if it has no such record - then the
	// sender ships the full state.
	bool delta = false;
	uint64_t upto = 0; // sender only: newest bin stamp of the state read
	std::string set;
	std::string key; // particle type byte + value, empty if not stored
	std::vector<BinMeta> bins;

	bool cemetery() const { return (flags & 0x01) != 0; }
};

struct Status {
	uint64_t epoch = 0;
	uint64_t next_seq = 0;
	uint64_t lost_upto_lut = 0;
	uint64_t n_overwritten = 0;
	uint8_t src_id = 0;
	uint64_t safe_lut = 0;
	uint64_t n_tombstones = 0;
	uint64_t n_raided = 0;
	uint64_t now_ms = 0; // citrusleaf epoch ms
	uint64_t n_objects = 0; // live + tombstone records in the namespace
};

constexpr uint32_t N_PARTITIONS = 4096;

inline uint32_t
partition_id(const Digest& d)
{
	return ((uint32_t)d[0] | ((uint32_t)d[1] << 8)) & (N_PARTITIONS - 1);
}

struct ClusterView {
	uint64_t key = 0;
	uint64_t self = 0;
	bool at_rest = false;
	uint32_t n_masters = 0;
	std::vector<uint64_t> nodes; // succession list
	std::vector<bool> masters;   // [pid] - this node is the acting master

	bool has(uint64_t node) const {
		for (auto n : nodes) { if (n == node) { return true; } }
		return false;
	}
};

using IntBins = std::vector<std::pair<std::string, int64_t>>;

struct RingEntry {
	Digest digest;
	uint64_t lut;
};

struct PullResult {
	uint64_t epoch = 0;
	uint64_t oldest = 0;
	uint64_t start = 0;
	uint64_t end = 0;
	uint64_t lost_upto_lut = 0;
	std::vector<RingEntry> entries;
};

struct ScanPart {
	uint32_t pid;
	bool complete;
	std::vector<Digest> digests;
};

class LocalClient {
public:
	LocalClient(std::string host, int port, std::string ns, int timeout_ms = 10000)
		: host_(std::move(host)), port_(port), ns_(std::move(ns)),
		  timeout_ms_(timeout_ms) {}
	~LocalClient() { close_fd(fd_); }

	LocalClient(const LocalClient&) = delete;
	LocalClient& operator=(const LocalClient&) = delete;

	bool status(Status& st);
	bool pull(uint64_t from_seq, uint32_t max, PullResult& out);
	// The node answers with at most a few MiB (plus one record): digests it
	// did not get to are returned in 'deferred' - ask for them again. So
	// records of any size ship, a few per request if they are large.
	bool read_meta(const std::vector<Digest>& digests, std::vector<RecMeta>& out,
			std::vector<Digest>& deferred);
	// resume (single partition only): continue after this digest. A partition
	// returned incomplete continues after its last digest - or, if it has
	// none (response full before its turn), is simply asked for again.
	bool scan(uint32_t pid_begin, uint32_t pid_end, uint64_t since_lut,
			bool masters_only, std::vector<ScanPart>& out,
			const Digest* resume = nullptr);
	bool cluster(ClusterView& cv);
	bool set_safe_lut(uint64_t safe, uint64_t& now_safe);

	// Apply a shipped record - returns server result code or ERR_NET.
	int xdr_write(const RecMeta& rec);

	// Plain write of integer bins to a _ce_xdr record (other bins are kept).
	// Value nullopt-like: names in 'remove' are deleted. Returns result code.
	int put_ints(const Digest& d, const IntBins& bins, bool create_only = false,
			const std::vector<std::string>& remove = {});
	// Plain read of a _ce_xdr record's integer bins (cluster-wide - proxied).
	// Returns false on transport / server error; found false if no record.
	bool get_ints(const Digest& d, IntBins& bins, bool& found);

	// Info commands ("a\nb\n") - name -> value.
	bool info(const std::vector<std::string>& names,
			std::vector<std::pair<std::string, std::string>>& out);

	// The last request failed because the response was larger than we take
	// (a node without response budgets, many large records): ask for less.
	bool too_large() const { return too_large_; }

	const std::string& ns() const { return ns_; }
	const std::string& host() const { return host_; }
	int port() const { return port_; }

private:
	bool control(uint8_t cmd, const std::string& args, std::string& resp);
	bool roundtrip(uint8_t type, const std::string& body, uint8_t& rtype,
			std::string& rbody);
	bool ensure_connected();

	std::string host_;
	int port_;
	std::string ns_;
	int timeout_ms_;
	int fd_ = -1;
	bool too_large_ = false;
};

// Builds an as_msg body (header + fields + raw ops). Multi-byte header and
// field sizes are big-endian on the wire.
std::string build_as_msg(uint8_t info1, uint8_t info2, uint8_t info3,
		uint32_t record_ttl, const std::vector<std::pair<uint8_t, std::string>>& fields,
		const std::vector<std::string>& ops);

std::string build_op(uint8_t op, uint8_t ptype, const std::string& name,
		const std::string& value, bool has_lut, uint64_t stamp);

} // namespace cexdr
