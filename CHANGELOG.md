# Changelog

Versions are the Aerospike CE version the release is built from, plus an
optional package revision (`VERSION`). `packaging/release_notes.sh` puts the
section of the released version into the GitHub Release notes.

## 8.1.2.5-4

The Community Edition's limits on a cluster are lifted. The daemon is the
same as in 8.1.2.5-3.

### Changed

- **No Community Edition limits.** They are compile-time constants of the
  server; the patch raises them:

  | | Aerospike CE | this release |
  |---|---|---|
  | nodes in a cluster (and `mesh-seed-address-port` lines) | 8 | 256 |
  | namespaces | 2 | 32 |
  | a node's storage - "unique data": device or file size / (2 x replication factor), summed over its namespaces, checked at start | 5 TiB / 8 = 640 GiB | no limit |

  256 nodes is the most the server's cluster structures hold. A node uses
  more memory for it: 39 MB of heap with one namespace, 64 MB of resident
  memory with two (measured).

  Nothing else changes. The server is still the Community Edition: no rack
  awareness, no uniform balance, no compression, and no fast restart - a
  restart is a cold start that reads the whole device, so the more a node
  stores, the longer it is away (see `departed-safe-grace-ms`). And
  aerospike-ce-xdr still ships one namespace per daemon.

### Added

- `./verify.sh limits` (`tests/limits/`, in every level): nine nodes with 9
  mesh seeds, 3 namespaces and 4 TiB of (sparse) device files each form one
  cluster and serve all three namespaces. The control: Aerospike CE as
  published refuses the same configuration for the seeds, for the namespaces
  and for the storage, each alone. In `full`, the way out of a stock CE
  cluster at its limit (`limits.sh --grow`): eight stock CE nodes with data
  are replaced by this server one at a time, then nodes nine and ten join -
  every record is there at each step.
- A 10 + 10 node bed with 3 namespaces (`docker-compose.cluster10.yml`,
  `config/cluster10/`) and `./verify.sh cluster10` (in `full`): the whole
  suite - replication, faults, node restarts, chaos - on clusters larger than
  the Community Edition allows (`tests/test_limits.py`).

### Upgrading

- **From 8.1.2.5-3**: rolling, node by node; nodes of both releases form one
  cluster and the links between the DCs replicate throughout (same daemon,
  same protocol). Tested by `tests/upgrade/upgrade.sh`.
- **From stock CE** (no XDR namespace yet): rolling as well - stock CE nodes
  and nodes of this server form one cluster (`limits.sh --grow`). Turn XDR
  on afterwards.
- **Go beyond the limits only after every node of the cluster runs this
  release.** A node of an earlier release (or stock CE) ignores a ninth
  node - it logs `exceeding maximum supported cluster size 8`, the ninth
  stays out and the eight are not disturbed - and does not start on a
  configuration with more than 8 `mesh-seed-address-port` lines, more than 2
  namespaces or storage above the limit.
- **There is no way back from beyond the limits**: a cluster of more than 8
  nodes, or nodes with more than 2 namespaces or more storage than the
  limit, cannot be run by 8.1.2.5-3 or by stock CE again.

## 8.1.2.5-3

Hardening release: persistent storage, large records, clean shutdown, the
results of a full verification pass (sanitizers, fuzzing, memory), and a test
harness that verifies a change before it ships (`verify.sh`).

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
- **Stock CE started on an XDR namespace's file and served older data.**
  Stock CE cannot read records that carry XDR bin metadata or bin
  cemeteries; it skipped them at start and came up with whatever older
  copies were still in the file (deleted records included). A namespace with
  `conflict-resolve-writes` now marks its device / file header, and stock CE
  refuses to start on it ("device has 'single-bin' data ..."). Files written
  by earlier builds are marked at the first start of this one. See
  "Upgrading" for the way back to stock CE.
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
  (the single-node bed runs DC1 on a device file, the cluster bed runs DC1
  on memory + file).
- `./verify.sh [quick|standard|full|soak]` - one command that checks a
  change before it ships, in stages that each start a fresh bed and keep
  every log (`logs/verify/<time>/`): consistency of `VERSION`, changelog,
  patch file, README and sample config; unit tests; the suites on both beds;
  the suites with ASan / UBSan / LSan and TSan daemons; chaos; memory;
  rolling upgrade; storage files across server kinds; performance against
  the previous run; packages. `.github/workflows/ci.yml` runs `quick` on
  every push and pull request (any level on demand).
- Chaos test with an oracle (`tests/chaos.py`, `test_zzz_chaos.py`): writers
  at both DCs while faults are injected at random - daemon pause / SIGKILL /
  restart, link cut / delay / loss, node stop / kill and return, server cold
  start. Afterwards every key written by one DC must hold exactly what the
  acknowledged operations left, at both DCs; every key written by both must
  be equal at both DCs and each bin must be the last thing one of them did
  to it. Reproducible by seed (`CHAOS_SEED`).
- Memory test (`test_zzz_memory.py`): daemon resident memory, descriptors,
  threads and server heap stay flat over repeated cycles of reconnects,
  writes, bin deletes, replaces, large records, deletes and tombstone
  collection.
- Rolling upgrade test (`tests/upgrade/upgrade.sh`): from the previous
  release or any git ref to this tree, node by node under writes, with the
  old release's own config files. Storage test (`tests/upgrade/storage.sh`):
  adopting a stock CE data file, XDR off and on again, stock CE on an XDR
  namespace's file, a file written by the previous release.
- Daemon unit tests under ASan / UBSan (`make check`): transport, config
  parser (every directive, bound and rule), codec fuzzer with a seed.
- `aerospike-ce-xdr --check-config <file>` loads a config (key and
  certificate files included), prints a one-line summary and exits 0, or
  prints the error and exits 2. Use it before restarting a daemon.
- A 6 + 6 node bed (`docker-compose.cluster6.yml`).

### Changed

- `dc-name`, peer names and `namespace` are validated at start
  (`[A-Za-z0-9_.-]`, 63 / 31 characters).
- `batch-records` is an upper bound only - the server's response budget cuts
  batches of large records earlier.
- `run_performance.sh` compares a run with the recent runs (up to 8) of the
  same scenario and reports a regression when a metric is worse than the
  worst of them by more than the threshold. Compared with the previous run
  alone, lag percentiles of the saturated scenarios gave false alarms.

### Upgrading

Install both packages on every node. Tested by `tests/upgrade/upgrade.sh`,
node by node under writes at both DCs, with the old release's config files:

- **From 8.1.2.5-2**: rolling. The peer protocol is the same (v3) and links
  between 8.1.2.5-2 and 8.1.2.5-3 daemons replicate in both directions, so
  one DC can be upgraded after the other with no maintenance window.
- **From 8.1.2.5**: rolling within each DC, but that release speaks protocol
  v2 and has no link security - a link between an upgraded and a not yet
  upgraded DC does not replicate. Nothing is lost: both sides keep their
  changes and catch up once both DCs run this release. Keep the time between
  the two DCs short (the lag alerts fire meanwhile). STATS / PAUSE moved to
  `admin-listen` (127.0.0.1:3101) in 8.1.2.5-2.

With persistent storage, set `departed-safe-grace-ms` above the time a node
restart takes (a CE restart is always a cold start): a record deleted while a
node is away for longer comes back with that node (README, section 6).

**Going back to stock CE.** Once a namespace has run with
`conflict-resolve-writes`, stock CE refuses to start on its device / file
(see "Fixed"). Either keep this server and turn `conflict-resolve-writes`
off (the namespace then behaves like stock CE; tested), or move the data
through a client: back it up with asbackup, empty the device / file, start
stock CE and restore (this path was not tested here). Stock CE nodes cannot
share a cluster with nodes that hold XDR records.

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
