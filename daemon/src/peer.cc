#include "peer.h"

namespace cexdr {

namespace {

constexpr uint64_t REC_CEMETERY = 0x01;
constexpr uint64_t REC_DELTA = 0x02;
constexpr uint64_t REC_SET = 0x04;
constexpr uint64_t REC_KEY = 0x08;

constexpr uint8_t BIN_TOMB = 0x01;
constexpr uint8_t BIN_SRC = 0x02;
constexpr uint8_t BIN_LUT_EQ = 0x04;
constexpr uint8_t BIN_INT = 0x08;

// What the server accepts - anything else is not a record of ours (and a
// longer bin name would not even fit the op header's length byte).
constexpr size_t MAX_BIN_NAME = 15;
constexpr size_t MAX_SET_NAME = 63;
constexpr uint32_t MAX_BATCH_RECORDS = 1u << 20;
// Decoded bins cost far more memory than their bytes on the wire (a bin
// tombstone: 3 bytes -> a BinMeta) - bound a batch's total. No sender
// builds batches anywhere near this.
constexpr uint64_t MAX_BATCH_BINS = 1u << 24;
// Smallest encodings - a count can't promise more than the bytes left hold.
constexpr size_t MIN_REC_V3 = 24;
constexpr size_t MIN_BIN_V3 = 3;
constexpr size_t MIN_REC_V2 = 40;
constexpr size_t MIN_BIN_V2 = 17;

bool
names_ok(const RecMeta& rec)
{
	if (rec.set.size() > MAX_SET_NAME) {
		return false;
	}

	for (const auto& b : rec.bins) {
		if (b.name.empty() || b.name.size() > MAX_BIN_NAME) {
			return false;
		}
	}

	return true;
}

void
encode_record(Writer& w, const RecMeta& rec, uint64_t& prev_lut)
{
	uint64_t flags = (rec.cemetery() ? REC_CEMETERY : 0) | (rec.delta ? REC_DELTA : 0) |
			(rec.set.empty() ? 0 : REC_SET) | (rec.key.empty() ? 0 : REC_KEY);

	w.uv(flags);
	w.bytes(rec.digest.data(), rec.digest.size());
	w.uv(rec.void_time);
	w.sv((int64_t)(rec.rec_lut - prev_lut));
	prev_lut = rec.rec_lut;

	if (! rec.set.empty()) {
		w.strv(rec.set);
	}

	if (! rec.key.empty()) {
		w.strv(rec.key);
	}

	w.uv(rec.bins.size());

	if (rec.bins.empty()) {
		return;
	}

	uint8_t rsrc = rec.bins[0].src;

	w.u8(rsrc);

	for (const auto& b : rec.bins) {
		bool is_int = ! b.tomb && b.ptype == PARTICLE_INTEGER && b.value.size() == 8;
		uint8_t h = (b.tomb ? BIN_TOMB : 0) | (b.src != rsrc ? BIN_SRC : 0) |
				(b.lut == rec.rec_lut ? BIN_LUT_EQ : 0) | (is_int ? BIN_INT : 0);

		w.u8(h);
		w.strv(b.name);

		if ((h & BIN_LUT_EQ) == 0) {
			w.sv((int64_t)(rec.rec_lut - b.lut));
		}

		if ((h & BIN_SRC) != 0) {
			w.u8(b.src);
		}

		if (b.tomb) {
			continue;
		}

		w.u8(b.ptype);

		if (is_int) {
			uint64_t v = 0;

			for (char c : b.value) {
				v = (v << 8) | (uint8_t)c;
			}

			w.sv((int64_t)v);
		}
		else {
			w.strv(b.value);
		}
	}
}

bool
decode_record(Reader& r, RecMeta& rec, uint64_t& prev_lut)
{
	uint64_t flags = r.uv();

	rec.found = 1;
	rec.flags = (flags & REC_CEMETERY) != 0 ? 0x01 : 0;
	rec.delta = (flags & REC_DELTA) != 0;
	rec.digest = r.digest();
	rec.void_time = (uint32_t)r.uv();
	rec.rec_lut = prev_lut + (uint64_t)r.sv();
	prev_lut = rec.rec_lut;
	rec.set = (flags & REC_SET) != 0 ? r.strv() : std::string();
	rec.key = (flags & REC_KEY) != 0 ? r.strv() : std::string();

	uint64_t n = r.uv();

	if (! r.ok() || n > 0xffff || n > r.left() / MIN_BIN_V3) {
		return false;
	}

	rec.bins.clear();

	if (n == 0) {
		return names_ok(rec);
	}

	uint8_t rsrc = r.u8();

	rec.bins.reserve((size_t)n);

	for (uint64_t i = 0; i < n && r.ok(); i++) {
		BinMeta b;
		uint8_t h = r.u8();

		b.name = r.strv();
		b.lut = (h & BIN_LUT_EQ) != 0 ? rec.rec_lut : rec.rec_lut - (uint64_t)r.sv();
		b.src = (h & BIN_SRC) != 0 ? r.u8() : rsrc;
		b.tomb = (h & BIN_TOMB) != 0;

		if (! b.tomb) {
			b.ptype = r.u8();

			if ((h & BIN_INT) != 0) {
				uint64_t v = (uint64_t)r.sv();

				b.value.resize(8);

				for (int k = 7; k >= 0; k--) {
					b.value[(size_t)k] = (char)(v & 0xff);
					v >>= 8;
				}
			}
			else {
				b.value = r.strv();
			}
		}

		rec.bins.push_back(std::move(b));
	}

	return r.ok() && names_ok(rec);
}

bool
decode_record_v2(Reader& r, RecMeta& rec)
{
	rec.digest = r.digest();
	rec.found = 1;
	rec.delta = false;
	rec.flags = r.u8();
	rec.void_time = r.u32le();
	rec.rec_lut = r.u64le();
	rec.set = r.str8();
	rec.key = r.str32();

	uint16_t n = r.u16le();

	rec.bins.clear();

	if (! r.ok() || n > r.left() / MIN_BIN_V2) {
		return false;
	}

	rec.bins.reserve(n);

	for (uint16_t i = 0; i < n && r.ok(); i++) {
		BinMeta b;

		b.name = r.str8();
		b.lut = r.u64le();
		b.src = r.u8();
		b.tomb = r.u8() != 0;
		b.ptype = r.u8();
		b.value = r.str32();
		rec.bins.push_back(std::move(b));
	}

	return r.ok() && names_ok(rec);
}

} // namespace

void
encode_batch(Writer& w, uint64_t id, const std::vector<RecMeta>& recs)
{
	uint64_t base = recs.empty() ? 0 : recs[0].rec_lut;
	uint64_t prev = base;

	w.uv(id);
	w.uv(recs.size());
	w.uv(base);

	for (const auto& r : recs) {
		encode_record(w, r, prev);
	}
}

bool
decode_batch(Reader& r, uint8_t version, uint64_t& id, std::vector<RecMeta>& recs)
{
	uint64_t n_bins = 0;

	recs.clear();

	if (version == 2) {
		id = r.u64le();

		uint32_t n = r.u32le();

		if (! r.ok() || n > MAX_BATCH_RECORDS || n > r.left() / MIN_REC_V2) {
			return false;
		}

		recs.resize(n);

		for (uint32_t i = 0; i < n; i++) {
			if (! decode_record_v2(r, recs[i]) ||
					(n_bins += recs[i].bins.size()) > MAX_BATCH_BINS) {
				return false;
			}
		}

		return r.ok();
	}

	id = r.uv();

	uint64_t n = r.uv();
	uint64_t prev = r.uv();

	if (! r.ok() || n > MAX_BATCH_RECORDS || n > r.left() / MIN_REC_V3) {
		return false;
	}

	recs.resize((size_t)n);

	for (uint64_t i = 0; i < n; i++) {
		if (! decode_record(r, recs[(size_t)i], prev) ||
				(n_bins += recs[(size_t)i].bins.size()) > MAX_BATCH_BINS) {
			return false;
		}
	}

	return r.ok();
}

void
encode_ack(Writer& w, uint8_t version, const BatchAck& a)
{
	if (version == 2) {
		w.u64le(a.id);
		w.u32le(a.applied);
		w.u32le(a.lost);
		w.u32le(a.skipped);
		w.u32le(a.failed);
		return;
	}

	w.uv(a.id);
	w.uv(a.applied);
	w.uv(a.lost);
	w.uv(a.skipped);
	w.uv(a.failed);
	w.uv(a.need_full.size());

	for (const auto& d : a.need_full) {
		w.bytes(d.data(), d.size());
	}
}

bool
decode_ack(Reader& r, BatchAck& a)
{
	a.id = r.uv();
	a.applied = (uint32_t)r.uv();
	a.lost = (uint32_t)r.uv();
	a.skipped = (uint32_t)r.uv();
	a.failed = (uint32_t)r.uv();

	uint64_t n = r.uv();

	if (! r.ok() || n > MAX_BATCH_RECORDS || n > r.left() / sizeof(Digest)) {
		return false;
	}

	a.need_full.resize((size_t)n);

	for (auto& d : a.need_full) {
		d = r.digest();
	}

	return r.ok();
}

} // namespace cexdr
