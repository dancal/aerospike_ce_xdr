// Round-trip + mutation fuzz of the peer codec (make check - ASan/UBSan):
//   codec_fuzz [rounds] [seed]      (default 20000 rounds, seed 12345)
// Every batch is encoded, decoded and compared; then mutated copies (bit
// flips, truncation, splices) and pure random input go through the decoders,
// which must reject or accept them without touching memory they do not own.
#include <cstdio>
#include <cstdlib>
#include <random>

#include "peer.h"

using namespace cexdr;

static std::mt19937_64 rng(12345);
static uint64_t rnd(uint64_t n) { return n == 0 ? 0 : rng() % n; }

static std::string rstr(size_t max) {
	std::string s(rnd(max + 1), '\0');
	for (auto& c : s) c = (char)rnd(256);
	return s;
}

static RecMeta rrec() {
	RecMeta r;
	for (auto& b : r.digest) b = (uint8_t)rnd(256);
	r.found = 1;
	r.flags = (uint8_t)rnd(2);
	r.delta = rnd(2) != 0;
	r.void_time = rnd(3) == 0 ? 0 : (uint32_t)rng();
	r.rec_lut = rnd(4) == 0 ? rng() : 500000000000ULL + rnd(1000000);
	if (rnd(2)) r.set = rstr(63);
	if (rnd(3) == 0) r.key = rstr(300);
	size_t nb = rnd(4) == 0 ? 0 : rnd(40);
	for (size_t i = 0; i < nb; i++) {
		BinMeta b;
		b.name = rstr(14) + "x"; // 1..15 bytes, as the decoder requires
		b.lut = rnd(5) == 0 ? rng() : r.rec_lut - rnd(100000) + rnd(3);
		b.src = (uint8_t)rnd(4);
		b.tomb = rnd(6) == 0;
		if (! b.tomb) {
			b.ptype = (uint8_t)(rnd(3) == 0 ? PARTICLE_INTEGER : rnd(30));
			b.value = b.ptype == PARTICLE_INTEGER && rnd(8) != 0 ? std::string(8, '\0') : rstr(rnd(20) == 0 ? 5000 : 64);
			if (b.ptype == PARTICLE_INTEGER && b.value.size() == 8)
				for (auto& c : b.value) c = (char)rnd(256);
		}
		r.bins.push_back(b);
	}
	return r;
}

static bool eq(const RecMeta& a, const RecMeta& b) {
	if (a.digest != b.digest || (a.flags & 1) != (b.flags & 1) || a.delta != b.delta ||
			a.void_time != b.void_time || a.rec_lut != b.rec_lut || a.set != b.set ||
			a.key != b.key || a.bins.size() != b.bins.size()) return false;
	for (size_t i = 0; i < a.bins.size(); i++) {
		const BinMeta& x = a.bins[i]; const BinMeta& y = b.bins[i];
		if (x.name != y.name || x.lut != y.lut || x.src != y.src || x.tomb != y.tomb) return false;
		if (! x.tomb && (x.ptype != y.ptype || x.value != y.value)) return false;
	}
	return true;
}

int main(int argc, char** argv) {
	int rounds = argc > 1 ? atoi(argv[1]) : 20000;
	uint64_t seed = argc > 2 ? strtoull(argv[2], nullptr, 10) : 12345;

	rng.seed(seed);
	uint64_t n_rt = 0, n_mut = 0, n_mut_ok = 0, n_rand_ok = 0;

	for (int it = 0; it < rounds; it++) {
		std::vector<RecMeta> recs(rnd(30));
		for (auto& r : recs) r = rrec();
		uint64_t id = rng();
		Writer w;
		encode_batch(w, id, recs);

		{ // round trip
			Reader r(w.b);
			uint64_t id2 = 0;
			std::vector<RecMeta> out;
			if (! decode_batch(r, 3, id2, out) || id2 != id || out.size() != recs.size()) {
				printf("ROUNDTRIP FAIL (decode) it=%d seed=%lu\n", it, (unsigned long)seed); return 1;
			}
			for (size_t i = 0; i < recs.size(); i++)
				if (! eq(recs[i], out[i])) { printf("ROUNDTRIP FAIL (rec %zu) it=%d seed=%lu\n", i, it, (unsigned long)seed); return 1; }
			n_rt++;
		}

		// mutations of a valid batch: bit flips, truncation, splices
		for (int m = 0; m < 20 && ! w.b.empty(); m++) {
			std::string x = w.b;
			switch (rnd(4)) {
			case 0: for (int k = 0; k < 1 + (int)rnd(4); k++) x[rnd(x.size())] ^= (char)(1u << rnd(8)); break;
			case 1: x.resize(rnd(x.size())); break;
			case 2: { size_t at = rnd(x.size()); for (int k = 0; k < 10 && at + k < x.size(); k++) x[at + k] = (char)0xff; break; }
			case 3: x.insert(rnd(x.size()), rstr(16)); break;
			}
			for (uint8_t ver : { (uint8_t)3, (uint8_t)2 }) {
				Reader r(x);
				uint64_t id2 = 0;
				std::vector<RecMeta> out;
				n_mut++;
				if (decode_batch(r, ver, id2, out)) n_mut_ok++;
			}
			Reader ra(x);
			BatchAck a;
			decode_ack(ra, a);
		}

		// pure random input
		for (int m = 0; m < 10; m++) {
			std::string x = rstr(rnd(3) == 0 ? 4000 : 200);
			for (uint8_t ver : { (uint8_t)3, (uint8_t)2 }) {
				Reader r(x);
				uint64_t id2 = 0;
				std::vector<RecMeta> out;
				if (decode_batch(r, ver, id2, out)) n_rand_ok++;
			}
			Reader ra(x);
			BatchAck a;
			decode_ack(ra, a);
		}

		// ack round trip (both versions decode as v3 only on the sender)
		BatchAck a, b;
		a.id = rng(); a.applied = (uint32_t)rng(); a.lost = (uint32_t)rng();
		a.skipped = (uint32_t)rng(); a.failed = (uint32_t)rng();
		a.need_full.resize(rnd(50));
		for (auto& d : a.need_full) for (auto& c : d) c = (uint8_t)rnd(256);
		Writer wa;
		encode_ack(wa, 3, a);
		Reader ra(wa.b);
		if (! decode_ack(ra, b) || b.id != a.id || b.applied != a.applied || b.lost != a.lost ||
				b.skipped != a.skipped || b.failed != a.failed || b.need_full != a.need_full) {
			printf("ACK ROUNDTRIP FAIL it=%d seed=%lu\n", it, (unsigned long)seed); return 1;
		}
	}

	printf("ok (seed %lu): %lu batch round trips, %lu mutated decodes (%lu accepted), %lu random accepted\n",
			(unsigned long)seed, n_rt, n_mut, n_mut_ok, n_rand_ok);
	return 0;
}
