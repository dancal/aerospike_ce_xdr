// aerospike-ce-xdr - daemon-to-daemon protocol.
//
// Frame: u32le length (type + payload), u8 type, payload. All integers LE.
//
//   HELLO      u8 version, u8 src-id, str16 dc-name, str16 namespace
//   HELLO_ACK  u8 src-id, str16 dc-name, u64 server-epoch
//   BATCH      u64 batch-id, u32 n, n x record
//   BATCH_ACK  u64 batch-id, u32 applied, u32 lost, u32 skipped, u32 failed
//   HEARTBEAT  u64 lst (everything the sender stamped below it is applied here)
//   HB_ACK     u64 server-epoch
//   STATS      (empty)                       -> STATS_REPLY str32 json
//   PAUSE      u8 on (test/ops hook: stop/start shipping) -> PAUSE_ACK
//
//   record:    digest[20], u8 flags, u32 void-time, str8 set, str32 key,
//              u16 n-bins, n x (str8 name, u64 lut, u8 src, u8 tomb,
//              u8 particle-type, str32 value)
#pragma once

#include <cstdint>
#include <string>

#include "asclient.h"
#include "util.h"

namespace cexdr {

constexpr uint8_t PEER_PROTO_VERSION = 1;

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

constexpr uint32_t MAX_FRAME = 512u << 20;

bool send_frame(int fd, uint8_t type, const std::string& payload);
bool recv_frame(int fd, uint8_t& type, std::string& payload);

void encode_record(Writer& w, const RecMeta& rec);
bool decode_record(Reader& r, RecMeta& rec);

} // namespace cexdr
