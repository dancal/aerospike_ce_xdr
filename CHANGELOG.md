# Changelog

Versions are the Aerospike CE version the release is built from, plus an
optional package revision (`VERSION`). `packaging/release_notes.sh` puts the
section of the released version into the GitHub Release notes.

## 8.1.2.5-3

Hardening release: persistent storage, large records, clean shutdown, and the
results of a full verification pass (sanitizers, fuzzing, memory).

### Fixed

- **A persistent node coming back with older copies could revert records.**
  While a node was away, records deleted, collected and created again kept
  their new value on the other nodes - until the node returned with its old
  copies, which won the migrations by generation. That DC then held values
  the other DC had replaced, for good. XDR namespaces now always resolve
  conflicts within the cluster by `last-update-time` (whatever
  `conflict-resolution-policy` says; changing it at run time is refused).
- **Large records stopped replication.** Many records of a few hundred KB in
  one burst made the local read exceed its limit, and shipping never got
  past them. The server now answers READ_META within a size budget and the
  daemon asks again for the rest; unacknowledged batches are bounded by
  bytes (64 MiB) as well as by count. Records up to the maximum record size
  ship, a few MiB per batch.
- **Cold start lost XDR state.** With `storage-engine device` or
  `memory { file ... }` a restarted node now restores which records were
  written by XDR and its delete tombstones (bin cemeteries) from the file;
  the remote DC does not resync. A namespace restarted with
  `conflict-resolve-writes` turned off drops the cemeteries left in its file.
- **Read-touch was not replicated.** A TTL extended by a read
  (`default-read-touch-ttl-pct`) now ships like any other change.
- **Idle streams timed out.** Heartbeats went to the first stream only; with
  `peer-streams` > 1 a quiet stream was dropped by the receiver after
  `peer-timeout-ms`. Every stream carries heartbeats now.
- **One unreadable record blocked replication.** A record the local node
  cannot read (storage error) is retried three times, then skipped with an
  ERROR log and counted (`peer_read_errors_total`, alert `CeXdrReadErrors`).
- **Shutdown.** SIGTERM under load now joins every thread (inbound
  connections included) and exits 0; batches without an ack are shipped
  again by the peer.
- **Daemon memory after large records.** glibc raised its mmap / trim
  thresholds after the first large buffer was freed, and every thread's
  arena then kept megabytes of free memory (180 MB resident after a burst of
  700 KB records, never returned). The thresholds are fixed at start and
  `malloc_trim` runs once a minute (34 MB in the same test).
- LST no longer follows the stamps of shipped records (a key written more
  than 1,000 times a second runs ahead of the clock) - it follows marks of
  (ring sequence, node time).
- A scan page that returns nothing is no longer taken as complete; the
  acked-bin cache is invalidated when a handoff recovery starts or the
  remote cluster's epoch changes; router slots of nodes that left the
  cluster are reused.

### Added

- Limits for connections that have not authenticated yet: frames up to
  64 KiB and a deadline (`peer-timeout-ms`) until HELLO is accepted;
  `max-connections` (default 1024).
- Metrics: `inbound_rejected_total{reason="limit"}`,
  `inbound_max_idle_seconds`, `inbound_records_total{result="abandoned"}`,
  `peer_read_errors_total`. Alert rule `CeXdrReadErrors` (15 rules).
- Tests: large records in one burst, read-touch, heartbeats on every stream,
  oversized frame before HELLO, silent connection, clean stop, server cold
  start, a persistent node returning after deletes / with older copies
  (67 tests; the single-node bed runs DC1 on a device file, the cluster bed
  runs DC1 on memory + file).

### Changed

- `dc-name`, peer names and `namespace` are validated at start
  (`[A-Za-z0-9_.-]`, 63 / 31 characters).
- `batch-records` is an upper bound only - the server's response budget cuts
  batches of large records earlier.

### Upgrading

Install both packages on every node of both DCs. The peer protocol is
unchanged (v3); links between 8.1.2.5-2 and 8.1.2.5-3 daemons were not
tested, so upgrade both DCs in one maintenance window. With persistent
storage, set `departed-safe-grace-ms` above the time a node restart takes
(a CE restart is always a cold start): a record deleted while a node is away
for longer comes back with that node (README, section 6).

## 8.1.2.5-2

WAN link for DC pairs across oceans (not released as packages).

- Security: TLS 1.3 with a pre-shared key per DC pair (`peer-key`, PSK +
  ECDHE, key rotation) by default; mutual TLS with certificates optional.
  STATS / PAUSE moved to `admin-listen` (127.0.0.1:3101). Optional
  `peer-allow`.
- Bytes: protocol v3 (varint records), delta shipping (only the bins the
  peer lacks) with a full re-ship when the record is absent there,
  per-connection zstd streams.
- Long fat pipes: `peer-streams` parallel connections,
  `max-inflight-batches`, `tcp-buffer-bytes`, `tcp-congestion`.
- The receiving side applies on each partition's master instead of proxying
  through the local node.
- New metrics and alerts for bytes, compression, delta, routes, rejected
  connections and insecure links.

## 8.1.2.5

First release.

- Server patch for Aerospike CE 8.1.2.5: per-bin LUT / src-id stamps (HLC),
  bin-level last-writer-wins, delete floor and bin cemeteries, change ring,
  loopback control protocol, tomb raider by safe-LUT.
- `aerospike-ce-xdr` daemon (one per node): ships what its node masters,
  recovers by LST scan, hands partitions over on node failure, shares
  progress in the `_ce_xdr` set.
- Prometheus metrics on `:9146`, alert rules, Grafana dashboard.
- deb / rpm packages for ubuntu22.04, ubuntu24.04, debian12 and el9.
