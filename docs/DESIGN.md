# aerospike-ce-xdr design (as built)

**English** | [한국어](DESIGN.ko.md)

This document describes **the design as it is implemented now**. It covers `VERSION` 8.1.2.5-4 (CE 8.1.2.5, package revision 4).

- The study and the original development plan are in [`reports/에어로스파이크 엔터프라이즈 XDR 기능 분석.md`](../reports/에어로스파이크%20엔터프라이즈%20XDR%20기능%20분석.md) (in Korean). Where the implementation differs from the plan is listed in Part D of that report and in section 13 of this document.
- Building, testing, operating and performance are in the [README](../README.md).

## Contents

1. Goals and scope
2. Overall architecture
3. Data model
4. Merge rules
5. Server patch
6. Server ↔ daemon control protocol
7. Daemon structure and the shipping path
8. Daemon ↔ daemon protocol and WAN transport
9. Clusters
10. Deletes and tombstone collection
11. Failure handling
12. Distribution, packages, versions
13. Design decision record

---

## 1. Goals and scope

| Item | Decision |
|---|---|
| Direction | **Bidirectional (active-active)**. Verified with 2 DCs. The protocol and the peer configuration assume a mesh of N DCs. |
| Edition | **Aerospike CE** (8.1.2.5) + `patches/ce-xdr.patch` on both sides |
| Conflict resolution | **LWW per bin**. The global version is (LUT, src-id). Concurrent changes to different bins both stay; for the same bin the later value stays. |
| Deletes | **Guaranteed as far as possible**. Every delete leaves a tombstone (delete floor), collected only after both DCs are known to have applied it. |
| Structure | The server gets a minimal patch; shipping is done by **a separate daemon next to every node, `aerospike-ce-xdr` (C++17; the only dependencies are OpenSSL and zstd)**. |
| Clusters | Clusters of N nodes per DC. One daemon per node; each daemon ships only the changes its node is master for. |
| CE limits | The server patch raises the limits of the CE build: 256 nodes in a cluster (CE: 8), 32 namespaces (CE: 2), no limit on a node's storage (CE: 5 TiB ÷ 8). The other EE features (rack awareness, fast restart, compression, ...) are out of scope. |
| Out of scope | Strong Consistency mode, replicating truncate and eviction, merging concurrent operations on counters and CDTs (CRDT) |

## 2. Overall architecture

### 2.1 Deployment

```
 DC1 (src-id 1)                                                   DC2 (src-id 2)
┌─────────────────────────────────────────┐                     ┌─────────────────────────────────────────┐
│ node n1                                 │                     │ node m1                                 │
│  ┌───────────────┐ loopback ┌─────────┐ │ TLS+zstd :3100 ×N   │ ┌─────────┐ loopback ┌───────────────┐  │
│  │ asd (patched) │◀────────▶│ ce-xdr  │◀┼─────────────────────┼▶│ ce-xdr  │◀────────▶│ asd (patched) │  │
│  └───────────────┘  :3000   └────┬────┘ │  BATCH / ACK / HB   │ └────┬────┘  :3000   └───────────────┘  │
│ node n2   (same)                 │:9146 │                     │      │:9146   node m2   (same)          │
│ node n3   (same)                 │      │                     │      │        node m3   (same)          │
│    ▲ fabric / heartbeat (stock)  │      │                     │      │                                  │
└────┼─────────────────────────────┼──────┘                     └──────┼──────────────────────────────────┘
     │ replica writes, migrations  │ /metrics (pull)                   │ /metrics (pull)
                                   ▼                                   ▼
                            ┌──────────────────────── Prometheus ─────────────────────────┐
                            │ scrape every node :9146 · alerts.yml · Grafana dashboard    │
                            └─────────────────────────────────────────────────────────────┘
```

- **Every node** has the patched `asd` and `aerospike-ce-xdr` side by side. The daemon connects to its own node over loopback only (127.0.0.1:3000), because the server takes control commands on loopback only.
- Each daemon connects to **one** of the remote DC's daemons in its `peer` list, with `peer-streams` connections (streams). It starts at `node_id % n` and moves on to the next address of the list on failure. The remote DC's daemons spread evenly over this DC's daemons.
- A received record is written **directly on the master node of its partition** (router, section 8.7). The daemon therefore also connects to the service port (3000) of the other nodes of its DC. Only the control commands (type 5) are loopback-only; an XDR write is accepted from any node.
- A server alone only **records** changes and ships nothing. For replication the daemon must be there.
- Prometheus scrapes (pulls) `:9146/metrics` of every daemon. A daemon does not push metrics.

### 2.2 Inside a node

```
┌──────────────────────── asd (patched CE) ────────────────────────┐
│ client write ─▶ rw_utils_ce: HLC stamp · bin LWW · tombstones    │
│                     │ (master only)                              │
│                     ▼                                            │
│        change ring per XDR ns (digest, lut) ── 4M entries        │
│ tomb raider ◀── safe-LUT       type-5 control (loopback only):   │
│ (drops cemeteries < safe)      PULL READ_META SCAN SET_SAFE_LUT  │
│                                STATUS CLUSTER                    │
│ XDR write (INFO1_XDR + per-op stamp + field 251) ─▶ merge        │
└───────────────────────────────▲──────────────────▲───────────────┘
                     PULL/READ_META/SCAN/...       │ XDR write (apply pool)
┌───────────────────────────────┴──────────────────┴───────────────┐
│ aerospike-ce-xdr                                                 │
│  shipper (1 per peer)   ring → dedupe → READ_META → delta → BATCH┼─▶ peer
│                         recovery / scan catch-up / handoff scan  │  (TLS, zstd,
│  receiver               HELLO · BATCH · HEARTBEAT ◀──────────────┼── N streams)
│   └ apply pool          workers → partition master (router)      │
│  router (1 s)           peers-clear-std + replicas:max=1         │
│  admin                  STATS · PAUSE on admin-listen :3101      │
│  publisher (1 s)        CLUSTER view · _ce_xdr progress records  │
│                         cluster LST · safe-LUT · epoch · alarms  │
│  metrics HTTP           GET /metrics /health                     │
└──────────────────────────────────────────────────────────────────┘
```

### 2.3 The path of one replicated write

```
client ──put──▶ DC1 master asd
                 1. stamp bins (lut = max(now, rec.lut+1), src = 0/local)
                 2. replicate to DC1 replicas (stock fabric)
                 3. append (digest, lut) to the change ring   ← master only
DC1 daemon ◀─PULL─ ring (every pull-interval-ms)
            4. dedupe digests, READ_META: all bins + stamps, tombstones, void-time, rec-lut
            5. keep only bins DC2 lacks (delta), BATCH ──TLS/zstd──▶ DC2 daemon
               (round-robin over streams, up to max-inflight-batches unacked)
DC2 daemon  6. XDR write to the partition's master asd (router; local node as fallback)
DC2 asd     7. per bin: apply only if incoming stamp > current (else LOST_CONFLICT)
            8. not put in the ring (XDR writes are never re-shipped)
DC2 daemon ──BATCH_ACK──▶ DC1 daemon: 9. LST advances, checkpoint in _ce_xdr
```

## 3. Data model

| Concept | Representation |
|---|---|
| **stamp** | (LUT of 40 bits in ms, src-id of 8 bits), compared lexicographically. On the wire it is 8 bytes per op: bits 63..56 are the src, 39..0 the LUT. |
| **record LUT (HLC)** | A local write sets `lut = max(now, rec.lut + 1)`. An XDR apply sets `lut = max(old_lut, max bin stamp, the source's rec-lut)`: it **keeps the source's LUT** and does not use the arrival time. |
| **bin metadata** | Every bin stores a LUT and a src-id (the fields of CE's flat format, brought to life). `lut == 0` means "same as the record LUT", `src == 0` means "local origin". |
| **bin tombstone** | A bin with a stamp and no value. It keeps a deleted bin from coming back through an old write that arrives late. |
| **delete floor** | The record-level delete stamp, stored in the reserved bin `__xdr_floor__`. Every bin **strictly older** than the floor counts as a tombstone. |
| **bin cemetery** | A record without a single live bin. It stays in the index but looks not-found to clients. |
| **void-time** | The absolute expiry time. Merged by LWW on the record LUT (section 4); only on a tie by max-merge (0 = never expires wins). |
| **change ring** | One in-memory ring per XDR namespace. An entry is (digest, lut), 28 bytes; 4,194,304 entries by default (112 MiB). Changed with the server environment variable `CE_XDR_RING_ENTRIES`. Overwriting raises `lost_upto_lut`. |
| **reserved set `_ce_xdr`** | The set that holds the daemons' progress records and the metadata shared by the cluster (section 9.2). It is not put into the ring, so it is not replicated to other DCs. |

## 4. Merge rules

The state is "record = (floor F, per bin (stamp, value or tombstone))". Each element takes the larger stamp, so merging is **commutative, associative and idempotent**: the same change received several times, in any order, gives the same result. Once every stamp has reached every DC, the two DCs have converged to the same state.

| Operation | Rule |
|---|---|
| Local write | The written bins get `(t, local)`. A NULL write and a bin delete become a tombstone `(t, local)`. Refused when an existing bin LUT is more than 60 seconds ahead of the current time (the skew bound). |
| Local delete | The delete is turned into a write: every bin becomes a tombstone, `F = (t, local)`, and the record becomes a cemetery. |
| replace | Handled as "tombstone everything + the new bins". The new bins have the same stamp as the floor and so survive. |
| XDR apply (bin) | `cur = bin exists ? stamp(bin) : F`. Applied **only when the incoming stamp > cur**. Ignored when equal (idempotent). |
| XDR apply (floor) | When `F_in > F`, F is raised and the bins at or below F become tombstones. |
| Result | OK if anything was applied; `LOST_CONFLICT` if everything lost. The daemon treats both as handled. |
| void-time | Incoming rec-lut > existing rec-lut: the incoming value; smaller: the existing one; equal: max-merge (0 = never expires wins). So **shortening a TTL replicates** too. |
| Restoring the side that expired | A record that expired on one side comes back **with all its bins** when a later write arrives from the other side. That is why all bins of a record are shipped by default (`ship-local-bins-only false`). |

Because it is LWW, with **truly concurrent writes to the same bin**, counters and concurrent CDT operations one side's result is lost. The outcome is deterministic, so both DCs keep the same value.

## 5. Server patch (`patches/ce-xdr.patch`, 22 files)

| File | Change |
|---|---|
| `as/include/base/xdr_ext.h`, `as/src/base/xdr_ext.c` (new) | Change ring, the type-5 control commands (section 6) and their response budget, tomb raider, floor / tombstone helpers, stamp encoding, helpers that restore cemeteries at cold start |
| `as/src/transaction/rw_utils_ce.c` | Per-bin resolve, applying stamps, turning a delete into a write, HLC, void-time LWW, unwind on failure. Handles field 251 (void-time + rec-lut + flags); a delta for a record that does not exist is refused with `NOT_FOUND`. Validates the stamps of an XDR write (within 40 bits, within clock + 7 days) and applies the skew bound to local writes (only stamps set by another DC count) |
| `as/src/storage/drv_common_ce.c`, `drv_ssd_ce.c`, `drv_mem_ce.c` | **Cold start**: restores `xdr_write`, the cemetery bit and the tombstone statistics of the records read from the file into the index, also when a newer version of the same record turns live ↔ cemetery. Cemeteries are not put into the set index. When the cold start is done, `xdr_ext_cold_start_done()` is called: cemeteries left in a namespace with `conflict-resolve-writes` off (a namespace that had it on before) are all dropped then - during the load they hide old copies, and afterwards nothing (no safe-LUT) would ever collect them. **Device mark**: an XDR namespace sets `0x80 \| 0x02` in the flags of the device / file header (`XDR_EXT_DEVICE_MARK`). `0x02` is the place of `single-bin`, which CE removed, so stock CE refuses to start on this file with "single-bin is no longer supported". The patched server takes it for the XDR mark when `0x80` is there as well and lets it pass (`0x02` without `0x80` is refused exactly like stock). A file written by an earlier build gets the mark at its first start. |
| `as/src/base/bin_ce.c`, `record_ce.c`, `as/src/storage/flat_ce.c` | Bin tombstone state, cemetery statistics and set-index handling, persisting the src-id and the cemetery flag |
| `as/src/base/record.c` | **Replica writes are not put into the ring.** A record is shipped only by the daemon of the master that executed the write. |
| `as/src/transaction/write.c`, `read_touch.c`, `as/src/base/udf_record.c` | Reading the existing bins on replace; keeping bin LUTs fixed in read-touch and UDFs. A read-touch enters the ring as a local change even on a record written by XDR (the extended TTL replicates). |
| `as/src/transaction/delete_ce.c` | Refuses batch / internal deletes in an XDR namespace (no deletes without a floor). |
| `as/src/base/cfg.c`, `cfg_info.c` | Accepts `xdr { src-id }`, `conflict-resolve-writes`, `xdr-tomb-raider-period`. The server's `dc` context is refused. A dynamic change of an XDR namespace's `conflict-resolution-policy` to `generation` is refused. |
| `as/src/base/xdr_ce.c` | Connects the hooks to xdr_ext. A write that came in by XDR is not put into the ring (no loops). |
| `as/src/Makefile` | Builds `xdr_ext.c` |
| `as/include/fabric/hb.h`, `as/src/fabric/hb.c`, `as/include/base/cfg.h`, `as/include/storage/storage.h` | **No CE build limits** (independent of XDR). All four are compile-time constants wrapped in `#ifndef`. `AS_CLUSTER_SZ` 8 → 256 (the number of nodes in a cluster and of mesh seeds; a power of two, and 256 is the ceiling because succession indexes are `uint8_t`), the heartbeat's own bound `ASC` (`2 << 2`) → `AS_CLUSTER_SZ`, `AS_NAMESPACE_SZ` 2 → 32, `AS_NODE_STORAGE_SZ` 5 TiB ÷ 8 → 0 (the "Community Edition limit exceeded" check at start is not made). Without `ASC` a ninth node is ignored at the heartbeat level. |

Checks at start:
- With a namespace that has `conflict-resolve-writes true` and no `src-id`, the server does not start.
- Nor with eviction configured in an XDR namespace.
- The `conflict-resolution-policy` of an XDR namespace is fixed to `last-update-time` (whatever is configured), so that the later version also wins in migrations and duplicate resolution inside a cluster. Cold start and replica writes go by LUT in stock CE already. With the stock default `generation`, a record that was deleted, had its cemetery collected and was created again while a persistent node was away would lose to the returning node's old copy (which has the larger generation); this DC alone would go back to the old value, and since that change does not enter the ring it would differ from the other DC for good. The record LUT never goes backwards: `max(now, last+1)` on a local write, `max(existing, incoming)` on an XDR write. With equal LUTs the generation decides (an XDR write that changed bins without raising the LUT).
- Without an XDR namespace no ring is created either, so the server **behaves exactly like stock CE** (apart from the three limits above).

## 6. Server ↔ daemon control protocol

- The daemon connects to the local node (127.0.0.1) with the ordinary client protocol.
- Control commands travel in custom field 250 of a **type-5 message**. The server handles them only when they come from a loopback peer.

| Command | Request | Response / meaning |
|---|---|---|
| `PULL` 1 | from-seq, max | Server epoch, ring range (oldest/start/end), `lost_upto_lut`, (digest, lut)[]. When the daemon's cursor is behind oldest, there is a **gap** (section 7.2). |
| `READ_META` 2 | digest[], [flag `0x01 BUDGET`] | Per record: found (0 absent, 1 present, 2 read error, 3 not read) and all bins, stamps, tombstones, floor, void-time, rec-lut, cemetery flag. With BUDGET, the digests after the response exceeded 8 MiB are not read and come back as found 3 (the first record is always read). The daemon asks for them again. |
| `SCAN` 3 | partition range, since-LUT, [masters-only], [resume digest], [flag `0x01 BUDGET`] | The digests of the records with `last_update > since`. Above `CE_XDR_SCAN_MAX` per partition (default 200,000) the result is cut, and the daemon asks again from the last digest. With BUDGET, the partitions after the whole response exceeded twice that come back as (incomplete, 0 records) and the daemon asks for them again from the beginning. With masters-only, a partition this node is not master of ends with an empty result. |
| `SET_SAFE_LUT` 4 | lut | The tomb raider collects cemeteries older than this. It may only grow, and cannot exceed the server time − 1 second. |
| `STATUS` 5 | - | Server epoch, ring next/lost/overwritten, src-id, safe-LUT, number of tombstones, number collected, server time, number of records |
| `CLUSTER` 6 | - | Cluster key, own node-id, whether at rest, number of master partitions, list of succession nodes, **bitmap of master partitions (4096 bits)** |

The daemon asks for a change to be applied with an **XDR write** of this form:
- the `INFO1_XDR` bit
- an 8-byte stamp per op (a tombstone is a NULL particle)
- field 251: void-time (be32) + the source's rec-lut (be64) [+ u8 flags: `0x01 DELTA`]. With DELTA, a record that did not exist before this write (generation 0) is refused with `AS_ERR_NOT_FOUND` (section 8.6).

It goes through proxying and replica replication like an ordinary write, so the node that receives it need not be the master. Unlike the control commands, an XDR write is accepted from outside loopback as well. The daemon sends a record directly to its partition's master (section 8.7).

## 7. Daemon structure and the shipping path

### 7.1 Threads

| Component | Role |
|---|---|
| shipper (1 per peer) | The connection (N streams, TLS, HELLO) and PULL → dedupe digests → READ_META → select the delta → send BATCH. Batches are spread round-robin over the streams, and up to `max-inflight-batches` (64) are sent without an ack to hide the WAN RTT. Heartbeats announce its own LST and the cluster LST. It also runs recovery, scan catch-up and handoff scans. |
| receiver | One per connection (at most `max-connections`). Parses frames and hands batches to the **apply pool**. Batches can be applied concurrently - with LWW the result is the same. Acks are sent in order by a per-connection acker. Transient errors are retried. Before HELLO only frames of 64 KiB are read, and a connection that does not finish the TLS handshake and HELLO within `peer-timeout-ms` is dropped. When a connection breaks, the batches it had queued are dropped without being applied (the sender ships them again). |
| apply pool | `apply-threads` (32) workers send an XDR write per record over a connection to the partition's master node (connections per node in every worker). When the master is unknown or the connection fails, the record goes to the local node and that node is avoided for 5 seconds. |
| router (1 s) | Gets the addresses of the cluster's nodes from the local node's `node` and `peers-clear-std`, and each node's master bitmap from `replicas:max=1`, and builds the partition → node table. When two nodes claim the same partition, the one with the larger regime is used. |
| admin | Accepts STATS/PAUSE on `admin-listen` (default 127.0.0.1:3101), in plaintext. |
| publisher (1 s) | Refreshes the cluster view (detects gained partitions), checks the epoch, records progress, computes the cluster LST and the safe-LUT, raises alarms, cleans up the records of departed nodes, logs statistics. |
| metrics | A small HTTP server that answers `GET /metrics`, `/` and `/health` on `metrics-listen` (default 0.0.0.0:9146). |

### 7.2 LST and the shipping path

The **LST** (last shipped time) is the line "every local change with a stamp below this has been applied at the peer". Every time the shipper looks at STATUS it remembers the pair (ring next-seq, server time) as a **mark**: every change below that seq happened up to that time, and every later change is stamped after it. When the ring has been shipped up to a mark's seq and acked, the LST is raised to `that mark's time − lst-margin-ms`. The margin allows for writes in progress that have not reached the ring yet. The stamps of the shipped records are not used to raise it, because the stamps of a record written more than 1,000 times per second run ahead of the clock (HLC).

**Shutdown**: on SIGTERM the shipper, publisher and listener are joined, the sockets of the incoming connections are closed and their threads awaited, then the apply pool and the router are joined. Batches that were not acked are shipped again by the other side (idempotent).

**Memory**: all the daemon holds on to are the zstd contexts per stream, the ack cache per peer (about 10 MB) and the thread stacks; there are no queues. Batch and record buffers live only while they are processed. At start it pins glibc's mmap and trim thresholds to 128 KiB. Without that, glibc raises the thresholds to the size of the first large buffer that is freed (up to 32 / 64 MiB), and from then on every per-thread arena (32 apply threads, ...) keeps that much free memory to itself. The resident memory that stayed at 180 MB after receiving 450 records of 700 KB comes back to 34 MB with the thresholds pinned. The publisher also calls `malloc_trim` every 60 seconds.

```
                 ┌─────────────── normal ───────────────┐
 start ─▶ recovery(LST) ─▶ ring shipping ◀───────────────┘
              ▲               │ gap (ring overwritten)        ─┐
              │               │ server restart (epoch change)  │
              │               │ ship failure / reconnect       ├─▶ recovery: SCAN since LST
              │               │ remote cluster epoch change ───┘    (all bins if resync_all)
              │               │ backlog > max(scan-catchup-min-backlog, ns records)
              │               └─▶ scan catch-up (once per changed record, cheaper than the ring)
              │ partition gained (failover / migration)
              └── handoff scan: masters-only, from the cluster floor, LST held meanwhile
```

- Every path ends in "ship the records changed since the LST again, in their current state". Applying is idempotent, so shipping something twice is safe.
- The path is the same however long an outage lasts. The time is proportional to the **number of distinct records** changed during it.
- The daemon queues nothing during an outage, so its memory does not grow.
- The LST is recorded (checkpointed) in `_ce_xdr` every second. A restarted daemon recovers from that value.

## 8. Daemon ↔ daemon protocol and WAN transport

### 8.1 Layers

```
 BATCH / ACK / HEARTBEAT ...          (protocol v3, 8.2)
 frame: u32le len | u8 type | payload  type bit 0x80 = payload is zstd (8.4)
 TLS 1.3: pre-shared key or certificates (8.5, optional but required on a WAN)
 TCP :3100 × peer-streams              (8.3)
```

### 8.2 Frames (v3)

| Frame | Contents |
|---|---|
| `HELLO` | u8 version (3), u8 src-id, str16 dc-name, str16 namespace, u64 node-id, u8 features (`FEAT_ZSTD`) |
| `HELLO_ACK` | u8 src-id, str16 dc-name, u64 **cluster epoch**, u64 node-id, u8 accepted features. The sender disconnects when the src-id is 0 or its own, or the dc-name is not the expected peer. Compression starts after this frame. |
| `BATCH` | uv batch-id, uv number of records, uv base-lut, record[] |
| `BATCH_ACK` | uv batch-id, uv applied, uv lost, uv skipped, uv failed, uv n, **need-full digest[20] × n** |
| `HEARTBEAT` / `HB_ACK` | The sending node's LST and the sending **cluster's** LST / the cluster epoch. Sent on every stream, and only while no batch is in flight (the receiver drops a quiet stream after `peer-timeout-ms`). The epoch is read from the first stream's answer. |
| `STATS` / `PAUSE` | Admin port only (on the peer port as well only with TLS off, and only before HELLO). |

A record (uv = unsigned LEB128, sv = zigzag varint):

```
uv flags (CEMETERY | DELTA | SET | KEY) · digest[20] · uv void-time
sv (rec-lut − previous record's rec-lut)   ← only the difference, within a batch
[strv set] [strv key] · uv n-bins · [u8 default src]
bin × n:  u8 h (TOMB | SRC | LUT_EQ | INT) · strv name
          [sv (rec-lut − bin lut)] (omitted with LUT_EQ) · [u8 src] (only when not the default src)
          unless tomb: u8 particle type · with INT an sv integer, otherwise a strv value
```

Compared with v2 (fixed-width integers, str8/str32 lengths) a record header shrinks from about 40 B to about 27 B, and an integer bin from about 24 B + name to about 4..8 B + name (zstd comes after that). A receiver decodes v2 and v3 according to the version in HELLO and writes its acks in that version too. A sender uses v3 only. So when the DCs are upgraded one at a time, only the direction out of the upgraded side pauses for a while, and it catches up from the LST once the other side is up.

### 8.3 Several streams

- `peer-streams` (default 2) connections are opened to one remote daemon. Batches are spread round-robin, and acks are awaited **in the order sent**. Each stream acks in the order received, so the next ack on the stream of the batch at the head is that batch's ack.
- Window = `peer-streams × max-inflight-batches × batch-records`. The throughput ceiling is roughly window ÷ RTT. More streams also mean a TCP congestion window and loss recovery per connection, which gives far more throughput than one connection on a long, lossy link.
- When any stream fails, the whole link is closed and reconnected, and everything after the LST is shipped again. Duplicates are harmless with LWW.

### 8.4 Compression

- When both sides agree in HELLO/HELLO_ACK, **one zstd stream per direction** of a connection is used (level `compression-level`, window 8 MiB).
- Every frame ends with `ZSTD_e_flush`, so each frame decodes on its own and latency does not grow. The window spans frames, so repeated set names, bin names and values of earlier batches serve as a dictionary for later ones.
- Payloads below 128 B (acks, heartbeats) are not compressed. The receiver limits the decompressed size to 512 MiB.

### 8.5 Security

**Default: TLS 1.3 with an external PSK (`peer-key`)**

- One 32-byte key per DC pair, in the configuration of both sides. No certificates needed.
- The PSK identity is `<connecting DC>.<key id>`; the key id is the first 8 bytes (hex) of `SHA-256("aerospike-ce-xdr psk id v1" ‖ key)`. The receiver picks the key by it (several keys during a rotation). The key itself is not revealed.
- The key is bound to `TLS_AES_128_GCM_SHA256`. If the server picked a suite with another hash, OpenSSL would drop the PSK, so with PSK the TLS 1.3 suites are restricted to the SHA-256 family (AES-128-GCM, ChaCha20-Poly1305).
- The key exchange is `psk_dhe_ke` (the OpenSSL default; `SSL_OP_ALLOW_NO_DHE_KEX` is not set). A key that leaks later does not open past traffic.
- The sender offers the key through `SSL_set_psk_use_session_callback`. After the handshake it checks with `SSL_session_reused` that the server took the key (falling back to certificates counts as a failure).
- The receiver looks up identity → key in `SSL_CTX_set_psk_find_session_callback`. When found, that key's DC is recorded on the SSL. With an unknown identity the handshake goes on without a PSK and, there being no certificate, fails. Using a PSK as resumption with peer verification on needs a session id context (`SSL_CTX_set_session_id_context`).
- At HELLO: for a DC with a `peer-key`, a connection is accepted only when **the DC of the key that authenticated the link == the dc-name in HELLO**.

**Optional: certificates (mutual TLS)**

- With `tls-cert`, `tls-key` and `tls-ca`, peers without a `peer-key` are connected by certificate. The minimum version is 1.3; `tls-min-version 1.2` allows 1.2 as well, with ECDHE + AES-GCM/ChaCha20 only.
- Sender: checks that the other side's certificate chains to the CA and carries `tls-name <peer>` (default: the peer DC's name) as a DNS SAN/CN (`SSL_set1_host`).
- Receiver: demands a client certificate (`VERIFY_FAIL_IF_NO_PEER_CERT`). The dc-name in HELLO must be a configured peer, and that DC's `tls-name` must be in the client certificate (`X509_check_host`).

**Both**

- If any is on, everything is encrypted: the daemon refuses to start when some peer has neither a `peer-key` nor certificates. Compression, renegotiation and session tickets are off.
- Restricting networks is the server firewall's job first. The daemon's `peer-allow` (CIDR) is optional; an address outside the list is dropped right after accept (IPv4-mapped IPv6 included).
- Separate administration: STATS/PAUSE moved to `admin-listen` (default: loopback). With TLS on, the peer port takes no admin requests.
- Implementation: TLS sockets are non-blocking and waiting is done with `poll()`. On an incoming connection two threads, the reader and the acker, use one SSL object, so SSL calls are serialized by a mutex and waiting happens outside it. A long-waiting read therefore does not block a write.

### 8.6 Delta and need-full

The sender does not ship bins the remote already has. For every record it computes:

```
since = min(this node's LST, cluster LST)    ← every stamp below this is at the remote (0 = everything with resync_all)
floor = max(since, acked[digest] + 1)        ← acked: the largest bin stamp of that record's state the remote acked
bins to ship = bins with src == local DC and lut ≥ floor
if none, the single latest bin (for changes of the void-time only, such as a touch)
if only part is shipped, the DELTA flag
```

- **acked cache**: per peer, direct-mapped with 2^18 slots (digest, upto, gen). Only the records of acked batches go in. **When the cluster changes** (another node may have written a lower stamp to this record) and **when the remote epoch changes** (the remote lost data), the generation is raised and everything is invalid. On the same node a new local stamp is always larger than the record's existing stamps, because of the HLC, so no new bin appears below upto.
- **Bins of remote origin** are not shipped in a delta. The DC that made the bin ships it to the remote itself (full mesh assumed). A cemetery record (a delete) is always shipped in full.
- **need-full**: the server looks at the flag byte of field 251 (`XDR_WRITE_F_DELTA`) and, when the record did not exist (generation 0: newly created or expired), refuses with `AS_ERR_NOT_FOUND`. The receiving daemon puts that digest into the need-full list of the ack. The sender ships those records again in full before `ship_digests` returns. So when the LST is raised, the remote has the whole record.

### 8.7 Direct apply (router)

- Every second the local node's `node` and `peers-clear-std` (`gen,port,[[NODEID,tls,[addr[:port],...]],...]`) are read for the node addresses, and each node's `replicas:max=1` (`ns:regime,1,<base64 4096-bit>`, bit order `0x80 >> (pid & 7)`) for the master table.
- An apply worker holds a connection per node index and sends the XDR write to the master of the record's partition. When its own node is the master it uses the loopback connection.
- When the table is stale, the node that receives the write proxies it (no effect on correctness). When a node cannot be reached, the write goes to the local node and that node is avoided for 5 seconds. See `apply_route_total{route}` and `apply_direct_fallbacks_total`.

## 9. Clusters

### 9.1 Who ships

- Only **writes executed by the master** enter the ring. Replicas record nothing. A record is therefore shipped once whatever the RF, and with N nodes N daemons share the shipping.
- A receiving daemon writes to its own node; when that is not the master, the server proxies to the master.

### 9.2 Shared metadata (set `_ce_xdr`, one bin per node, name = key + base36 node-id)

| Record | Bins | Meaning |
|---|---|---|
| `out:<dc>-><peer>` | `L<node>`, `T<node>`, `E<node>`, `R<node>` | The LST the node published (with handoff holds applied), the time it was recorded, the remote epoch it knows, whether it is in resync_all |
| `in:<dc><-<peer>` | `I<node>` | The **remote cluster's LST** that node received by heartbeat |
| `epoch:<dc>` | `e` | A random cluster epoch. Created create-only, and created again only when it is missing in 3 consecutive checks (= the whole cluster lost its data). |

- These records are replicated with the RF, so they survive the death of a node.
- The writes are ordinary as_msg and are proxied from anywhere in the cluster.

### 9.3 Cluster floor and safe point

```
cluster LST (floor) = min over current nodes of L<node>        (a node missing → unknown, no GC)
                      + departed nodes for departed-safe-grace-ms (60 s)
                      + departed nodes' L for recovery floors for departed-retain-ms (1 h)
inbound             = max over nodes of I<node>                (what the remote cluster has applied here)
safe-LUT            = min(cluster LST, inbound)  ──SET_SAFE_LUT──▶ every node's tomb raider
```

For a tombstone below the safe-LUT all of this is known:
- every node of this cluster has shipped it to the remote;
- every node of the remote cluster has shipped up to there to this side.

So collecting it cannot let an old write that arrives late bring the record back.

### 9.4 Taking over partitions (failover, migration)

```
node n1 dies ──▶ n2, n3 become masters of n1's partitions (stock CE)
publisher (n2): CLUSTER bitmap shows gained pids
   ──▶ GainWork{pids, since = cluster floor (includes n1's last L), n}
   ──▶ eff LST held at `since` until done        (safe point cannot pass it)
   ──▶ SCAN masters-only on gained pids since floor, paged (resume digest)
   ──▶ ship current state of every changed record ──▶ release hold
```

- The changes the dead node had not shipped are still on the replicas. The new master ships again from the floor, so nothing is missed.
- A node that **lost** a partition keeps shipping the changes it had recorded. For those it can no longer ship because the record has already moved, it keeps its LST below them for `handoff-grace-ms` (30 s) (skip_hold), so that the new master's recovery point covers them.
- When one remote node restarts, the cluster epoch stays and nothing is resent in full. The epoch changes only when the whole cluster lost its data; then the remote daemons resend every bin, whatever its origin, with `resync_all`.

## 10. Deletes and tombstone collection

1. On a client's single-record delete the server turns it into a write that writes the floor and tombstones. The record becomes a cemetery and enters the ring.
2. The daemon ships the cemetery state (floor included) as it is. The record becomes a cemetery at the receiver too.
3. The tomb raider (`xdr-tomb-raider-period`, default 120 seconds) removes only cemeteries older than the safe-LUT.
4. During an outage the safe-LUT stands still, so tombstones are **kept for the whole outage**. There is no time-based forced collection. Many deletes grow the memory, so watch the `tombstones` metric and the server's memory.

A UDF delete leaves only bin tombstones, no floor. Batch deletes and internal deletes are refused in an XDR namespace.

## 11. Failure handling

| Situation | Detected by | What happens |
|---|---|---|
| WAN outage / black hole | send/recv timeout (`peer-timeout-ms`, 10 s), keepalive | Reconnects (rotating through the addresses, backoff ≤ 1 s) and recovers from the LST. Tombstones are kept during the outage. |
| Daemon restart | - | Recovers from the LST of the checkpoint (the floor of the records of the same node and of the nodes within the retain time). |
| Local server restart | the server epoch in STATUS/PULL changes | The ring is not trusted; recovers from the LST. For a persistent namespace the cold start restores the XDR state and the cluster epoch record is still there, so the other DC does not resend everything. |
| Large records | the READ_META response budget (found 3) | One response (a few MiB) is shipped as one batch and the rest is asked for again. The batches waiting for an ack are limited by count and by bytes (64 MiB). |
| A local record that cannot be read | READ_META found 2 | Read again 3 times; if it still fails, an ERROR is logged (with the digest) and the record is skipped (`peer_read_errors_total`). One record must not stop all replication. |
| Silent or excessive connections | the deadline before HELLO, the frame limit, `max-connections` | Dropped (`inbound_rejected_total`). |
| Ring overflow | cursor < oldest | Covered by a SCAN from the LST. |
| A persistent node returns with old copies | migration | An XDR namespace resolves by `last-update-time`, so the later version stays (section 5, checks at start). For a delete whose cemetery was collected and that was **not created again**, that node's old copy can come back (README section 6). |
| Node failure, migration | the CLUSTER bitmap | The handoff scan of section 9.4 |
| A node without a daemon | `nodes_reporting < cluster_size` | The cluster LST counts as unknown and collection stops (`CeXdrNodeNotReporting`). |
| The remote cluster loses its data | the epoch in HELLO_ACK/HB_ACK changes | The LST goes back to 0 and everything is resent with `resync_all`. |
| Clock difference | the skew bound on local writes (60 s) | NTP is assumed. The judgement of "latest" is off by the difference. |

## 12. Distribution, packages, versions

### 12.1 The packages and what they install

```
aerospike-ce-xdr-server-8.1.2.5-4-<distro>        aerospike-ce-xdr-8.1.2.5-4-<distro>
 ├ /usr/bin/asd (patched), asd-coldstart           ├ /usr/bin/aerospike-ce-xdr
 ├ /usr/lib/systemd/system/aerospike.service       ├ /usr/lib/systemd/system/aerospike-ce-xdr.service
 ├ /etc/aerospike/aerospike.conf        (conffile) │    (DynamicUser, After=aerospike.service, not enabled)
 ├ /etc/sysconfig/aerospike             (conffile) ├ /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf (conffile)
 │    CE_XDR_RING_ENTRIES / CE_XDR_SCAN_MAX         └ /usr/share/doc/aerospike-ce-xdr/{README.md, README.ko.md, monitoring/}
 ├ /etc/aerospike/sample/aerospike_ce_xdr.conf
 ├ /opt/aerospike/... (+ doc/ce-xdr.patch)
 └ Provides/Conflicts/Replaces aerospike-server-community
```

- Both packages are installed on **every node** of both DCs.
- The server package replaces the stock `aerospike-server-community` in place. Its name differs, so an upgrade from the stock repository cannot overwrite the patched server.
- The daemon's service refuses to start until the 3 required lines of the configuration (`dc-name`, `namespace`, `peer`) are filled in. It is not enabled automatically at installation.

### 12.2 Versions

- There is **one** version. `VERSION` is the pinned CE version, and it is the release version and the version of the packages and the daemon.
- The upstream commit to build is in `packaging/server.commit`.
- A re-release that changes only XDR on the same server gets a revision, as in `8.1.2.5-3`.
- `asd --version` shows `8.1.2.5`, like upstream (tool compatibility).
- `packaging/update_server.sh` finds the latest published CE from the "Publish CE vX to master" commits on upstream master. A vX tag that refers to an unpublished submodule (v8.2.0.0, for example) is skipped.

### 12.3 Build and release flow

```
VERSION + packaging/server.commit
   └▶ packaging/build_packages.sh <distro>
        pristine checkout (temps/pkg-src) ─▶ docker builder per distro
          apply patches/ce-xdr.patch ─▶ make (version pinned, telemetry off) ─▶ daemon make
          stage (upstream layout) ─▶ dpkg-deb / rpmbuild ─▶ dist/<VERSION>/ + SHA256SUMS
   └▶ packaging/smoke_test.sh <distro>: clean container, install, versions, asd + daemon, /metrics
git tag v<VERSION> && push ─▶ .github/workflows/release.yml
   version check ─▶ build+smoke × {ubuntu22.04, ubuntu24.04, debian12, el9} ─▶ GitHub Release
```

Before a release `./verify.sh full` must pass (README section 2.1). It runs, stage by stage: the static consistency checks, unit tests and the fuzzer, a cluster beyond the CE limits (9 nodes, 3 namespaces, 4 TiB per node) with the stock CE control and the growth out of a stock CE cluster, the suite on the four beds (single-node, 3+3, 6+6, 10+10), the same suite with sanitizer daemons, random faults + oracle, memory, rolling upgrade from the previous release, data file compatibility, performance and packages. `.github/workflows/ci.yml` runs the `quick` level on every push and PR.

## 13. Design decision record

| Decision | Choice | Reason |
|---|---|---|
| Where shipping lives | A separate daemon (EE: inside asd) | A requirement of the user. A small server patch makes it easy to follow CE versions, and WAN failures do not spread into asd. The daemon can be replaced without stopping the server. |
| Daemon language | C++17; the only dependencies are OpenSSL and zstd | The user's decision. The public clients do not support op stamps, so an own wire codec is needed. TLS and compression use proven libraries. |
| Unit of conflict resolution | The bin, LWW on (LUT, src-id) | A requirement of the user (keep concurrent changes, latest wins). The same semantics as EE's bin convergence. |
| LUT | HLC, nothing refused (+ a skew bound of 60 s) | A local write on top of an observed value is causally later, so it is right that it wins. Applications need no retry logic. |
| Deletes | Every delete becomes floor + cemetery, collected only after the safe point of both directions | "Deletes guaranteed as far as possible". Resurrection by an old write that arrives late is excluded in principle. |
| void-time | LWW on the record LUT (max-merge only on a tie) | The first plan was max-merge. The long-outage test showed that shortening a TTL did not replicate, so it was changed. |
| LUT of an XDR apply | Keeps the source's rec-lut | With the time of applying, the TTL LWW comparison inside a cluster depended on the shipping delay (found through a flaky test). |
| Ring | One per namespace, masters only, in memory | Instead of replica rings and a takeover decision (`lost_upto_lut ≤ LST`): simply "takeover = scan from the floor". SCAN guarantees correctness. |
| Where progress is stored | The reserved set `_ce_xdr` in the same namespace | Replication and durability for free, and no namespace of its own is used (when this was designed CE allowed only 2 namespaces). SMD is not used. |
| Cluster epoch | A create-only random value in `_ce_xdr` | With node epochs, every restart of one remote node caused a full resend. |
| CE limits | The server patch raises the constants (256 nodes, 32 namespaces, unlimited storage). No build option | The limits are compile-time constants; only the values change. One build means one thing to verify. 256 is the most the server's data structures hold. A cluster beyond the limits cannot go back to stock CE, but neither can the file of an XDR namespace (device mark). |
| Metrics port | 9146 | Does not collide with the official aerospike-prometheus-exporter (9145). |
| Version | One: the CE version (`VERSION`) | A separate release version is confusing (the user's decision). |
| Server package name | `aerospike-ce-xdr-server` (replaces stock) | So that a stock upgrade cannot silently overwrite the patched server. |
| Link security | TLS 1.3 with an external PSK (a key per DC pair, ECDHE) by default, certificates optional, a separate admin port | The link crosses public networks across an ocean (a requirement of the user). The user judged running certificates too heavy, so PSK is the default. Using TLS's PSK mode instead of home-made encryption gives its defences against replay and tampering as they are. Binding the authenticating key (or certificate) to the DC in HELLO prevents impersonation. IP restriction is done in the server's firewall (the user's decision). |
| Traffic volume | delta (LST + acked cache) + varint v3 + a zstd stream per connection | As few packets as possible (a requirement of the user). Changing one bin of a wide record travels at the size of one bin. A stream per connection also compresses what repeats between batches. |
| Safeguard for delta | The server refuses "a delta for a record that is not there" → resend by need-full | A record that expired or was lost at the remote must not come back with only some of its bins. The LST is raised only after the full resend is acked. |
| Several streams | N to the same remote daemon, one global FIFO of acks | On long, lossy links the window and the loss recovery of one TCP connection were the bottleneck. LWW needs no ordering, so only the ack order must be kept. |
| Applying received writes | Directly on the partition master (router) | Through the local node, about 5/6 of the writes in a 6-node cluster took one more proxy hop. A wrong table does not matter for correctness - the server proxies. |
| Persistent storage | The XDR state (XDR write or not, cemeteries) is restored from the file at cold start | In CE a restart is always a cold start. Without restoring, the deletes (cemeteries) would dissolve on the restarted node and deleted records would come back. |
| Going back to stock CE | A mark in the device / file header of an XDR namespace (the removed `single-bin` flag + 0x80) → stock CE refuses to start | Stock CE cannot read records with XDR bin metadata and cemeteries. Without the mark it skipped such records, started, and served the old copies left in the file (deleted records included) as good data (found by the storage scenario test). Stopping was chosen over silently serving wrong data. The flag is one stock already checks, so stock needs no change. |
| Conflict resolution inside a cluster | An XDR namespace is fixed to `last-update-time` | With the stock default `generation`, a persistent node returning with old copies overwrote re-created records (found by a cluster test). The same criterion as the LWW between DCs. |
| Large records | A response budget in the server + a bound on in-flight bytes | Cutting by `batch-records` alone let a response of large records exceed the limit, and shipping stalled. Cutting by size keeps a batch at a few MiB whatever the record size. |
| Computing the LST | Up to the point where a (ring seq, time) mark is acked | With the largest LUT of the shipped records, an HLC running ahead on a hot key pushed the LST into the future. |
| Connections before authentication | Frames of 64 KiB, a deadline, a bound on the number of connections | A party without the key cannot hold memory and threads. The firewall is the first line of defence, this is the second. |
| Daemon allocator | glibc's mmap and trim thresholds pinned to 128 KiB + periodic `malloc_trim` | With dynamic thresholds, the per-thread arenas kept free memory to themselves after large records were received once (resident 180 MB → 34 MB). |
