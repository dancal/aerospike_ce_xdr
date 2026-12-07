#include "peer.h"

namespace cexdr {

bool
send_frame(int fd, uint8_t type, const std::string& payload)
{
	Writer w;

	w.u32le((uint32_t)payload.size() + 1);
	w.u8(type);
	w.bytes(payload);

	return send_all(fd, w.b.data(), w.b.size());
}

bool
recv_frame(int fd, uint8_t& type, std::string& payload)
{
	uint8_t h[5];

	if (! recv_all(fd, h, 5)) {
		return false;
	}

	uint32_t len = (uint32_t)h[0] | ((uint32_t)h[1] << 8) |
			((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 24);

	if (len == 0 || len > MAX_FRAME) {
		return false;
	}

	type = h[4];
	payload.resize(len - 1);

	return len == 1 || recv_all(fd, &payload[0], len - 1);
}

void
encode_record(Writer& w, const RecMeta& rec)
{
	w.bytes(rec.digest.data(), rec.digest.size());
	w.u8(rec.flags);
	w.u32le(rec.void_time);
	w.u64le(rec.rec_lut);
	w.str8(rec.set);
	w.str32(rec.key);
	w.u16le((uint16_t)rec.bins.size());

	for (const auto& b : rec.bins) {
		w.str8(b.name);
		w.u64le(b.lut);
		w.u8(b.src);
		w.u8(b.tomb ? 1 : 0);
		w.u8(b.ptype);
		w.str32(b.value);
	}
}

bool
decode_record(Reader& r, RecMeta& rec)
{
	rec.digest = r.digest();
	rec.found = 1;
	rec.flags = r.u8();
	rec.void_time = r.u32le();
	rec.rec_lut = r.u64le();
	rec.set = r.str8();
	rec.key = r.str32();

	uint16_t n = r.u16le();

	rec.bins.clear();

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

	return r.ok();
}

} // namespace cexdr
