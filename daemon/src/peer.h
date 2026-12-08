// aerospike-ce-xdr - daemon-to-daemon protocol.
//
// Transport: see transport.h (frames, optional TLS, optional zstd).
//
// v3 (current; a receiver still accepts v2 senders):
//   HELLO      u8 version, u8 src-id, str16 dc-name, str16 namespace, u64 node-id,
//              u8 features (FEAT_ZSTD)
//   HELLO_ACK  u8 src-id, str16 dc-name, u64 cluster-epoch, u64 node-id,
//              u8 features accepted - compression starts after this frame
//   BATCH      uv batch-id, uv n, uv base-lut, n x record (compact, below)
//   BATCH_ACK  uv batch-id, uv applied, uv lost, uv skipped, uv failed,
//              uv n-need-full, n x digest[20] - delta records the receiver
//              could not apply (record absent there): resend them in full
//   HEARTBEAT  u64 lst of the sending node, u64 cluster lst (every change the
//              sending *cluster* stamped below it is applied here; 0 unknown)
//   HB_ACK     u64 cluster-epoch (changes only if the whole cluster lost data)
//   STATS      (empty)                       -> STATS_REPLY str32 json
//   PAUSE      u8 on (test/ops hook: stop/start shipping) -> PAUSE_ACK
//
//   record v3: uv flags (REC_CEMETERY, REC_DELTA, REC_SET, REC_KEY),
//              digest[20], uv void-time, sv (rec-lut - previous rec-lut),
//              [strv set], [strv key], uv n-bins, [u8 default src if n > 0],
//              n x bin:
//                u8 h (BIN_TOMB, BIN_SRC, BIN_LUT_EQ, BIN_INT), strv name,
//                [sv (rec-lut - bin lut)] unless BIN_LUT_EQ, [u8 src] if BIN_SRC,
//                unless tomb: u8 particle-type, value: sv int64 if BIN_INT
//                (8-byte big-endian integer particle), else strv bytes
//
// v2: fixed-width records (u8 flags, u32 void-time, u64 rec-lut, str8 set,
//     str32 key, u16 n-bins, n x (str8 name, u64 lut, u8 src, u8 tomb,
//     u8 particle-type, str32 value)), BATCH u64 id + u32 n, BATCH_ACK
//     u64 id + 4 x u32, no features.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "asclient.h"
#include "transport.h"
#include "util.h"

namespace cexdr {

constexpr uint8_t PEER_PROTO_VERSION = 3;
constexpr uint8_t PEER_PROTO_MIN = 2;

constexpr uint8_t FEAT_ZSTD = 0x01;

enum FrameType : uint8_t {
	F_HELLO = 1,
	F_HELLO_ACK = 2,
	F_BATCH = 3,
	F_BATCH_ACK = 4,
	F_HEARTBEAT = 5,
	F_HB_ACK = 6,
	F_STATS = 7,
	F_STATS_REPLY = 8,
	F_PAUSE = 9,
	F_PAUSE_ACK = 10,
};

struct BatchAck {
	uint64_t id = 0;
	uint32_t applied = 0;
	uint32_t lost = 0;
	uint32_t skipped = 0;
	uint32_t failed = 0;
	std::vector<Digest> need_full;
};

void encode_batch(Writer& w, uint64_t id, const std::vector<RecMeta>& recs);
bool decode_batch(Reader& r, uint8_t version, uint64_t& id, std::vector<RecMeta>& recs);

void encode_ack(Writer& w, uint8_t version, const BatchAck& a);
bool decode_ack(Reader& r, BatchAck& a);

} // namespace cexdr
