#include "asclient.h"

namespace cexdr {

//------------------------------------------------------------------------------
// Message building.
//

std::string
build_as_msg(uint8_t info1, uint8_t info2, uint8_t info3, uint32_t record_ttl,
		const std::vector<std::pair<uint8_t, std::string>>& fields,
		const std::vector<std::string>& ops)
{
	Writer w;

	w.u8(22); // header_sz
	w.u8(info1);
	w.u8(info2);
	w.u8(info3);
	w.u8(0); // info4
	w.u8(0); // result_code
	w.u32be(0); // generation
	w.u32be(record_ttl);
	w.u32be(10000); // transaction_ttl (ms)
	w.u16be((uint16_t)fields.size());
	w.u16be((uint16_t)ops.size());

	for (const auto& f : fields) {
		w.u32be((uint32_t)f.second.size() + 1);
		w.u8(f.first);
		w.bytes(f.second);
	}

	for (const auto& op : ops) {
		w.bytes(op);
	}

	return w.b;
}

std::string
build_op(uint8_t op, uint8_t ptype, const std::string& name,
		const std::string& value, bool has_lut, uint64_t stamp)
{
	Writer w;
	uint32_t op_sz = 4 + (uint32_t)name.size() + (has_lut ? 8 : 0) +
			(uint32_t)value.size();

	w.u32be(op_sz);
	w.u8(op);
	w.u8(ptype);
	w.u8(has_lut ? 0x01 : 0x00); // has_lut is bit 0 of the flags byte
	w.u8((uint8_t)name.size());
	w.bytes(name);

	if (has_lut) {
		w.u64be(stamp);
	}

	w.bytes(value);

	return w.b;
}

//------------------------------------------------------------------------------
// Transport.
//

bool
LocalClient::ensure_connected()
{
	if (fd_ >= 0) {
		return true;
	}

	fd_ = tcp_connect(host_, port_, timeout_ms_);

	return fd_ >= 0;
}

bool
LocalClient::roundtrip(uint8_t type, const std::string& body, uint8_t& rtype,
		std::string& rbody)
{
	too_large_ = false;

	for (int attempt = 0; attempt < 2; attempt++) {
		if (! ensure_connected()) {
			return false;
		}

		Writer w;
		uint64_t hdr = ((uint64_t)2 << 56) | ((uint64_t)type << 48) |
				(uint64_t)body.size();

		w.u64be(hdr);
		w.bytes(body);

		uint8_t rh[8];

		if (! send_all(fd_, w.b.data(), w.b.size()) || ! recv_all(fd_, rh, 8)) {
			close_fd(fd_);
			continue; // stale pooled connection - retry once
		}

		Reader r(rh, 8);
		uint8_t version = r.u8();
		rtype = r.u8();

		uint64_t sz = 0;

		for (int i = 2; i < 8; i++) {
			sz = (sz << 8) | rh[i];
		}

		if (version != 2 || sz > (256u << 20)) {
			too_large_ = version == 2;
			close_fd(fd_);
			return false;
		}

		rbody.resize(sz);

		if (sz != 0 && ! recv_all(fd_, &rbody[0], sz)) {
			close_fd(fd_);
			return false;
		}

		return true;
	}

	return false;
}

bool
LocalClient::control(uint8_t cmd, const std::string& args, std::string& resp)
{
	std::string payload;

	payload.push_back((char)cmd);
	payload += args;

	std::string body = build_as_msg(0, 0, 0, 0,
			{ { FIELD_NAMESPACE, ns_ }, { FIELD_XDR_CMD, payload } }, {});

	uint8_t rtype = 0;

	if (! roundtrip(PROTO_TYPE_INTERNAL_XDR, body, rtype, resp)) {
		return false;
	}

	if (rtype != PROTO_TYPE_INTERNAL_XDR || resp.empty()) {
		LOG_W("unexpected control response type %u size %zu", rtype, resp.size());
		close_fd(fd_);
		return false;
	}

	if ((uint8_t)resp[0] != AS_OK) {
		LOG_W("control command %u failed - result %u", cmd, (uint8_t)resp[0]);
		return false;
	}

	return true;
}

//------------------------------------------------------------------------------
// Control commands.
//

bool
LocalClient::status(Status& st)
{
	std::string resp;

	if (! control(XDR_CMD_STATUS, "", resp)) {
		return false;
	}

	Reader r(resp);

	r.u8();
	st.epoch = r.u64le();
	st.next_seq = r.u64le();
	st.lost_upto_lut = r.u64le();
	st.n_overwritten = r.u64le();
	st.src_id = r.u8();
	st.safe_lut = r.u64le();
	st.n_tombstones = r.u64le();
	st.n_raided = r.u64le();
	st.now_ms = r.u64le();

	bool ok = r.ok();

	if (r.left() >= 8) {
		st.n_objects = r.u64le(); // newer servers only
	}

	return ok;
}

bool
LocalClient::pull(uint64_t from_seq, uint32_t max, PullResult& out)
{
	Writer a;

	a.u64le(from_seq);
	a.u32le(max);

	std::string resp;

	if (! control(XDR_CMD_PULL, a.b, resp)) {
		return false;
	}

	Reader r(resp);

	r.u8();
	out.epoch = r.u64le();
	out.oldest = r.u64le();
	out.start = r.u64le();
	out.end = r.u64le();
	out.lost_upto_lut = r.u64le();

	uint32_t n = r.u32le();

	out.entries.clear();
	out.entries.reserve(n);

	for (uint32_t i = 0; i < n && r.ok(); i++) {
		RingEntry e;
		e.digest = r.digest();
		e.lut = r.u64le();
		out.entries.push_back(e);
	}

	return r.ok();
}

bool
LocalClient::read_meta(const std::vector<Digest>& digests, std::vector<RecMeta>& out,
		std::vector<Digest>& deferred)
{
	Writer a;

	a.u32le((uint32_t)digests.size());

	for (const auto& d : digests) {
		a.bytes(d.data(), d.size());
	}

	a.u8(XDR_REQ_F_BUDGET);

	out.clear();
	deferred.clear();

	std::string resp;

	if (! control(XDR_CMD_READ_META, a.b, resp)) {
		return false;
	}

	Reader r(resp);

	r.u8();

	uint32_t n = r.u32le();

	if (! r.ok() || n != digests.size()) {
		return false;
	}

	out.reserve(n);

	for (uint32_t i = 0; i < n && r.ok(); i++) {
		RecMeta m;

		m.digest = r.digest();
		m.found = r.u8();

		if (m.found == 3) {
			deferred.push_back(m.digest); // response full - not read
			continue;
		}

		if (m.found == 1) {
			m.rec_lut = r.u64le();
			m.void_time = r.u32le();
			m.gen = r.u16le();
			m.flags = r.u8();
			m.set = r.str8();
			m.key = r.str32();

			uint16_t n_bins = r.u16le();

			for (uint16_t b = 0; b < n_bins && r.ok(); b++) {
				BinMeta bm;

				bm.name = r.str8();
				bm.lut = r.u64le();
				bm.src = r.u8();
				bm.tomb = (r.u8() & 0x01) != 0;
				bm.ptype = r.u8();
				bm.value = r.str32();
				m.bins.push_back(std::move(bm));
			}
		}

		out.push_back(std::move(m));
	}

	return r.ok();
}

bool
LocalClient::scan(uint32_t pid_begin, uint32_t pid_end, uint64_t since_lut,
		bool masters_only, std::vector<ScanPart>& out, const Digest* resume)
{
	Writer a;

	a.u32le(pid_begin);
	a.u32le(pid_end);
	a.u64le(since_lut);
	a.u8(masters_only ? 1 : 0);
	a.u8(resume != nullptr ? 1 : 0);

	if (resume != nullptr) {
		a.bytes(resume->data(), resume->size());
	}

	a.u8(XDR_REQ_F_BUDGET);

	std::string resp;

	if (! control(XDR_CMD_SCAN, a.b, resp)) {
		return false;
	}

	Reader r(resp);

	r.u8();

	uint32_t n_parts = r.u32le();

	out.clear();

	for (uint32_t i = 0; i < n_parts && r.ok(); i++) {
		ScanPart p;

		p.pid = r.u32le();
		p.complete = r.u8() != 0;

		uint32_t n = r.u32le();

		p.digests.reserve(n);

		for (uint32_t k = 0; k < n && r.ok(); k++) {
			p.digests.push_back(r.digest());
		}

		out.push_back(std::move(p));
	}

	return r.ok();
}

bool
LocalClient::cluster(ClusterView& cv)
{
	std::string resp;

	if (! control(XDR_CMD_CLUSTER, "", resp)) {
		return false;
	}

	Reader r(resp);

	r.u8();
	cv.key = r.u64le();
	cv.self = r.u64le();
	cv.at_rest = r.u8() != 0;
	cv.n_masters = r.u32le();

	uint32_t n = r.u32le();

	cv.nodes.clear();

	for (uint32_t i = 0; i < n && r.ok(); i++) {
		cv.nodes.push_back(r.u64le());
	}

	std::string bm = r.bytes(N_PARTITIONS / 8);

	cv.masters.assign(N_PARTITIONS, false);

	for (uint32_t pid = 0; pid < N_PARTITIONS && r.ok(); pid++) {
		cv.masters[pid] = ((uint8_t)bm[pid >> 3] >> (pid & 7)) & 1;
	}

	return r.ok() && cv.self != 0;
}

bool
LocalClient::set_safe_lut(uint64_t safe, uint64_t& now_safe)
{
	Writer a;

	a.u64le(safe);

	std::string resp;

	if (! control(XDR_CMD_SET_SAFE_LUT, a.b, resp)) {
		return false;
	}

	Reader r(resp);

	r.u8();
	now_safe = r.u64le();

	return r.ok();
}

//------------------------------------------------------------------------------
// Writes.
//

int
LocalClient::xdr_write(const RecMeta& rec)
{
	std::vector<std::pair<uint8_t, std::string>> fields;

	fields.emplace_back(FIELD_NAMESPACE, ns_);

	if (! rec.set.empty()) {
		fields.emplace_back(FIELD_SET, rec.set);
	}

	if (! rec.key.empty()) {
		fields.emplace_back(FIELD_KEY, rec.key);
	}

	fields.emplace_back(FIELD_DIGEST,
			std::string((const char*)rec.digest.data(), rec.digest.size()));

	// Void-time + source record LUT: the void-time of the later write wins.
	// A cemetery's void-time (0) must not make a live destination immortal.
	// A delta write is refused if the record is absent here (field flags).
	if (! rec.cemetery() || rec.delta) {
		Writer vt;
		vt.u32be(rec.void_time);
		vt.u64be(rec.rec_lut);

		if (rec.delta) {
			vt.u8(XDR_WRITE_F_DELTA);
		}

		fields.emplace_back(FIELD_XDR_VOID_TIME, vt.b);
	}

	std::vector<std::string> ops;

	for (const auto& b : rec.bins) {
		uint64_t stamp = ((uint64_t)b.src << STAMP_SRC_SHIFT) | (b.lut & STAMP_LUT_MASK);

		if (b.tomb) {
			ops.push_back(build_op(OP_WRITE, PARTICLE_NULL, b.name, "", true, stamp));
		}
		else {
			ops.push_back(build_op(OP_WRITE, b.ptype, b.name, b.value, true, stamp));
		}
	}

	if (ops.empty()) {
		return AS_OK;
	}

	std::string body = build_as_msg(INFO1_XDR, INFO2_WRITE, 0, TTL_DONT_UPDATE,
			fields, ops);

	uint8_t rtype = 0;
	std::string resp;

	if (! roundtrip(PROTO_TYPE_AS_MSG, body, rtype, resp)) {
		return ERR_NET;
	}

	if (rtype != PROTO_TYPE_AS_MSG || resp.size() < 22) {
		close_fd(fd_);
		return ERR_NET;
	}

	return (uint8_t)resp[5];
}

int
LocalClient::put_ints(const Digest& d, const IntBins& bins, bool create_only,
		const std::vector<std::string>& remove)
{
	std::vector<std::string> ops;

	for (const auto& b : bins) {
		Writer v;
		v.u64be((uint64_t)b.second);
		ops.push_back(build_op(OP_WRITE, PARTICLE_INTEGER, b.first, v.b, false, 0));
	}

	for (const auto& name : remove) {
		ops.push_back(build_op(OP_WRITE, PARTICLE_NULL, name, "", false, 0));
	}

	std::string body = build_as_msg(0, INFO2_WRITE | (create_only ? INFO2_CREATE_ONLY : 0),
			0, 0,
			{ { FIELD_NAMESPACE, ns_ }, { FIELD_SET, META_SET },
			  { FIELD_DIGEST, std::string((const char*)d.data(), d.size()) } },
			ops);

	uint8_t rtype = 0;
	std::string resp;

	if (! roundtrip(PROTO_TYPE_AS_MSG, body, rtype, resp)) {
		return ERR_NET;
	}

	if (resp.size() < 22) {
		close_fd(fd_);
		return ERR_NET;
	}

	return (uint8_t)resp[5];
}

bool
LocalClient::get_ints(const Digest& d, IntBins& bins, bool& found)
{
	std::string body = build_as_msg(INFO1_READ | INFO1_GET_ALL, 0, 0, 0,
			{ { FIELD_NAMESPACE, ns_ }, { FIELD_SET, META_SET },
			  { FIELD_DIGEST, std::string((const char*)d.data(), d.size()) } },
			{});

	uint8_t rtype = 0;
	std::string resp;

	bins.clear();
	found = false;

	if (! roundtrip(PROTO_TYPE_AS_MSG, body, rtype, resp)) {
		return false;
	}

	if (rtype != PROTO_TYPE_AS_MSG || resp.size() < 22) {
		close_fd(fd_);
		return false;
	}

	uint8_t rc = (uint8_t)resp[5];

	if (rc == AS_ERR_NOT_FOUND) {
		return true;
	}

	if (rc != AS_OK) {
		return false;
	}

	Reader r((const uint8_t*)resp.data() + 18, resp.size() - 18);
	uint16_t n_fields = (uint16_t)((r.u8() << 8) | r.u8());
	uint16_t n_ops = (uint16_t)((r.u8() << 8) | r.u8());

	for (uint16_t i = 0; i < n_fields && r.ok(); i++) {
		uint32_t sz = r.u32be();
		r.bytes(sz);
	}

	for (uint16_t i = 0; i < n_ops && r.ok(); i++) {
		uint32_t op_sz = r.u32be();
		std::string op = r.bytes(op_sz);

		if (! r.ok() || op.size() < 4) {
			return false;
		}

		uint8_t ptype = (uint8_t)op[1];
		uint8_t name_sz = (uint8_t)op[3];

		if (4u + name_sz > op.size()) {
			return false;
		}

		std::string name = op.substr(4, name_sz);
		std::string value = op.substr(4 + name_sz);

		if (ptype != PARTICLE_INTEGER || value.size() != 8) {
			continue;
		}

		uint64_t v = 0;

		for (char ch : value) {
			v = (v << 8) | (uint8_t)ch;
		}

		bins.emplace_back(name, (int64_t)v);
	}

	found = true;

	return r.ok();
}

bool
LocalClient::info(const std::vector<std::string>& names,
		std::vector<std::pair<std::string, std::string>>& out)
{
	std::string body;

	for (const auto& n : names) {
		body += n;
		body += '\n';
	}

	uint8_t rtype = 0;
	std::string resp;

	if (! roundtrip(PROTO_TYPE_INFO, body, rtype, resp) || rtype != PROTO_TYPE_INFO) {
		close_fd(fd_);
		return false;
	}

	out.clear();

	size_t at = 0;

	while (at < resp.size()) {
		size_t nl = resp.find('\n', at);

		if (nl == std::string::npos) {
			nl = resp.size();
		}

		std::string line = resp.substr(at, nl - at);
		size_t tab = line.find('\t');

		if (tab != std::string::npos) {
			out.emplace_back(line.substr(0, tab), line.substr(tab + 1));
		}
		else if (! line.empty()) {
			out.emplace_back(line, "");
		}

		at = nl + 1;
	}

	return true;
}

} // namespace cexdr
