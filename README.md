# Aerospike CE XDR (aerospike-ce-xdr)

**English** | [한국어](README.ko.md)

**Bidirectional (active-active) XDR** for Aerospike Community Edition (8.1.2.5).

- **Parts**: the server gets a minimal patch; the shipping itself is done by a daemon next to every node, **`aerospike-ce-xdr` (C++17)**. The server patch alone replicates nothing - **both are needed**.
- **Conflict resolution**: last-writer-wins per bin. Deletes are replicated as tombstones.
- **Clusters**: N nodes per DC (6, for example), one daemon per node. A received write is applied **directly on the partition's master node** (no proxy).
- **No Community Edition limits**: the server patch raises the limits of the Community Edition build - cluster nodes 8 → **256**, namespaces 2 → **32**, and the limit on a node's storage (5 TiB ÷ 8) is **removed** (section 3.2).
- **Storage**: the memory engine and the persistent configurations (`device`, memory + file). After a restart (cold start) the XDR state comes back from the file as well (section 3.1).
- **WAN (IDCs across an ocean)**: the link between the daemons is **TLS 1.3 with a pre-shared key (PSK) per DC pair** (no certificates needed; certificates are possible), **zstd compression**, **delta shipping of the changed bins only**, varint packing, **several streams** per peer and deep pipelining (section 3.3).
- **Monitoring**: every daemon serves `:9146/metrics`; Prometheus scrapes (pulls) it.
- **Distribution**: two deb/rpm packages per distro (`aerospike-ce-xdr-server`, `aerospike-ce-xdr`), published as a GitHub Release (section 8). There is one version: the CE version (`VERSION`).
- **Verification**: one command, `./verify.sh`, checks a change - unit tests and a fuzzer, a cluster beyond the CE limits, the integration suite on four beds, sanitizers, random faults + an oracle, memory, rolling upgrade, data file compatibility, performance, packages (section 2.1; results in section 4).

```
        DC1 (src-id 1)                                   DC2 (src-id 2)
 ┌──────────────────────────────┐               ┌──────────────────────────────┐
 │ node 1                       │               │                       node 1 │
 │  asd ◀─loopback─▶ ce-xdr  ◀──┼─ TLS  :3100 ──┼──▶ ce-xdr ◀─loopback─▶ asd   │
 │ node 2                       │               │                       node 2 │
 │  asd ◀─loopback─▶ ce-xdr  ◀──┼───────────────┼──▶ ce-xdr ◀─loopback─▶ asd   │
 │ ... node N (same)            │               │            (same) node N ... │
 └───────────────────┬──────────┘               └──────────┬───────────────────┘
                     │ :9146/metrics                :9146  │
                     └──────────────▶ Prometheus ◀─────────┘
 asd = aerospike-ce-xdr-server (patched CE)   ce-xdr = aerospike-ce-xdr daemon
```

**Design documents**:
- [docs/DESIGN.md](docs/DESIGN.md): the design as built - architecture, data model, merge rules, protocol, clusters, failure handling, distribution.
- [reports/](reports/): the study of EE XDR and the original plan (in Korean). Part D lists what changed against the plan.

## 1. Directories

| Path | Contents |
|---|---|
| `temps/aerospike-server/` | The CE server source (not in the repository). On its first run `build_server.sh` fetches the 8.1.2.5 tag and applies the patch on a local branch `ce-xdr`. |
| `patches/ce-xdr.patch` | The whole server patch (base: tag `8.1.2.5`, "Publish CE v8.1.2.5 to master") |
| `daemon/` | Daemon source (`src/*.cc,h`, `Makefile`) - the only dependencies are OpenSSL and zstd |
| `docker/` | Dockerfiles: `builder` (server build), `aerospike` (server runtime), `daemon`, `tests`, `nettools`, `devbuild` (daemon unit tests and sanitizer builds) |
| `config/dc{1,2}/` | `aerospike.conf` and `aerospike-ce-xdr.conf` of the single-node bed |
| `config/cluster/dc{1,2}/` | Configuration of the cluster bed (3 nodes per DC, RF 2) - every node of a DC uses the same files |
| `docker-compose.yml` | Test bed of 2 DCs × (server + sidecar), project name `aerospike-ce-xdr` |
| `docker-compose.cluster.yml` | Cluster bed of 2 DCs × 3 nodes, project name `aerospike-ce-xdr-cluster` (+ profile `monitoring`: Prometheus) |
| `monitoring/` | Sample Prometheus configuration, alert rules (`alerts.yml`), Grafana dashboard (`grafana-dashboard.json`) |
| `verify.sh` | **Verifies a change in one run** (section 2.1). Results in `logs/verify/` (not in the repository) |
| `tests/` | 77 pytest integration tests (46 common + 11 for the single-node bed only + 17 for the cluster bed only + 2 for the 10-node bed only + 1 memory check; includes a real 75-second network partition), `netfault.py` (fault injection) |
| `tests/chaos.py`, `tests/scenario.py` | Random workload + oracle + random fault injection. Shared by the chaos test (`test_zzz_chaos.py`) and the upgrade and storage scenarios |
| `tests/upgrade/` | Rolling upgrade (`upgrade.sh`), data file compatibility (`storage.sh`: adopting stock CE data, turning XDR off, going back to stock CE, a file written by the previous release) |
| `tests/san/` | Compose overrides that run a bed with sanitizer-built daemons (ASan/UBSan/LSan, TSan × two beds) |
| `daemon/tests/` | Daemon unit tests (transport, configuration parser) and the codec fuzzer - `make check` (ASan/UBSan) |
| `tools/build_ref.sh` | Builds images of an earlier release (a git ref) and of stock CE (for the upgrade and rollback scenarios, `temps/ref/`) |
| `docker-compose.cluster6.yml`, `config/cluster6/` | Bed of 6 nodes per DC - an override that adds n4..n6 to the cluster bed |
| `docker-compose.cluster10.yml`, `config/cluster10/` | Bed of 10 nodes per DC - an override that adds n4..n10. **Larger than CE allows** (10 nodes, 10 mesh seeds, 3 namespaces) |
| `tests/limits/` | A cluster beyond the CE limits (`limits.sh`): nine nodes with 9 seeds, 3 namespaces and 4 TiB of files per node form one cluster, stock CE refuses the same configuration (`--stock`), and a stock CE cluster of 8 can be replaced node by node with this server and grown to 10 (`--grow`) |
| `.github/workflows/ci.yml` | `./verify.sh quick` on every push and PR |
| `run_performance.sh`, `tools/perf.py`, `tools/long_outage.py` | Performance / resilience benchmark, long-outage test - results in `perf_results/` (not in the repository) |
| `docker/nettools.Dockerfile` | iptables/tc image for fault injection (`aerospike-ce-xdr-nettools`) |
| `tools/xdr_meta.py` | Dumps a record's per-bin LUT / src / tombstone metadata (debugging) |
| `tools/bench.py` | Simple throughput / latency measurement |
| `docs/DESIGN.md`, `docs/DESIGN.ko.md` | Design document as built (architecture, data model, protocol, clusters, distribution), in English and in Korean |
| `reports/` | Study of EE XDR and the original development plan (Part D: changes against the plan; Korean) |
| `VERSION`, `packaging/server.commit` | The pinned CE server version (= the release version) and its upstream commit |
| `CHANGELOG.md` | Changes per version. The release notes include the version's section |
| `packaging/`, `.github/workflows/release.yml` | deb/rpm package build, install smoke test, GitHub Release automation (section 8) - results in `dist/` (not in the repository) |

## 2. Build, run, test

This section is about the docker test beds. For installing on real servers see section 8 (packages).

```bash
# 1) Build the server → aerospike-ce-xdr-server:latest   (log: logs/build.log)
#    The first run clones the CE 8.1.2.5 source, applies patches/ce-xdr.patch and builds the builder image
./build_server.sh

# 2) Build the daemon / test images and start the bed (no host port is published)
tools/gen_test_keys.sh          # peer link secrets of the test beds → config/tls/ (once; not in git)
                                #   single-node bed: pre-shared key (PSK), cluster bed: certificates
docker compose build
docker compose up -d

# 3) Integration tests (run inside aerospike-ce-xdr-net; docker.sock is mounted for the fault tests)
docker build -t aerospike-ce-xdr-nettools:latest -f docker/nettools.Dockerfile docker   # once
docker compose --profile test run --rm tests                         # everything (~4 min)
docker compose --profile test run --rm tests pytest -m "not slow"    # without the partition and chaos tests (~1.5 min)

# 3-1) Cluster bed (3 nodes per DC, RF 2) + Prometheus - sections 3.2 and 7
docker compose -f docker-compose.cluster.yml --profile monitoring up -d --wait
docker compose -f docker-compose.cluster.yml --profile test run --rm tests   # incl. the cluster-only tests (~6 min)

# 4) Performance tests (section 5)
./run_performance.sh            # standard (~8 min)
./run_performance.sh --quick    # short (~3 min)
./run_performance.sh --full     # 60 s of load + an outage that overflows the ring (~9 min)
./run_performance.sh --long-outage 4   # compressed long-outage test (~5 min, section 5.1)
./run_performance.sh --scenarios ocean # ocean-crossing link (RTT 250 ms, 0.5% loss, 200 Mbit/s) (section 5.2)

# Status / pause (simulates a broken link)
# (admin port admin-listen :3101 - with TLS on, the peer port 3100 does not take admin requests)
docker run --rm --network aerospike-ce-xdr-net --entrypoint /usr/bin/aerospike-ce-xdr aerospike-ce-xdr-daemon:latest --stats server-dc1:3101
docker run --rm --network aerospike-ce-xdr-net --entrypoint /usr/bin/aerospike-ce-xdr aerospike-ce-xdr-daemon:latest --pause server-dc1:3101 on|off

# A record's metadata (must run in the node's network namespace - loopback only)
docker run --rm --network container:aerospike-ce-xdr-server-dc1 -v $PWD/tools:/t aerospike-ce-xdr-tests:latest \
    python /t/xdr_meta.py test <set> <key>

docker compose down            # clean up (no volumes are used, so the data goes with the containers)
```

The host is shared with other services, so every container, network, image and volume name starts with `aerospike-ce-xdr` and no host port is published.

| What | Name |
|---|---|
| compose project / network | `aerospike-ce-xdr` / `aerospike-ce-xdr-net` |
| Server containers (service, DNS) | `aerospike-ce-xdr-server-dc1/2` (`server-dc1/2`) |
| Daemon containers (service) | `aerospike-ce-xdr-daemon-dc1/2` (`daemon-dc1/2`) |
| Daemon binary / configuration | `/usr/bin/aerospike-ce-xdr` / `/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf` |
| Images | `aerospike-ce-xdr-{server,daemon,tests,builder,nettools,devbuild}:latest`, package builders `aerospike-ce-xdr-pkg-builder:<distro>`, earlier releases `aerospike-ce-xdr-{server,daemon}:ref-<version>`, stock CE `aerospike-ce-xdr-server:stock` |
| Peer link keys and certificates (test beds) | `config/tls/` (made by `tools/gen_test_keys.sh`, not in git) → daemon `/etc/aerospike-ce-xdr/tls`, tests `/tls` |
| Inside the server | reserved set `_ce_xdr` (checkpoints, metadata shared by the cluster), environment variables `CE_XDR_RING_ENTRIES` and `CE_XDR_SCAN_MAX`, reserved bin `__xdr_floor__` |
| Cluster bed | project and network `aerospike-ce-xdr-cluster(-net)`, containers `aerospike-ce-xdr-cluster-{server,daemon}-dc{1,2}-n{1..3}` (`n{1..6}` on the 6-node bed, `n{1..10}` on the 10-node bed), `aerospike-ce-xdr-cluster-prometheus` |
| Limits bed (`tests/limits/`) | project and network `aerospike-ce-xdr-limits(-net)`, containers `aerospike-ce-xdr-limits-n{1..9}`, `aerospike-ce-xdr-limits-{check,stock}` |

### 2.1 Verifying a change (`verify.sh`)

After changing code, the server patch, a configuration or the documentation, check it with `verify.sh`. Every stage starts its bed anew; when a stage fails the rest still run, and a summary is printed at the end (exit code 1 if anything failed). Results are in `logs/verify/<time>/summary.txt` and one directory per stage (pytest output, the logs of every container). The beds are shared by name, so only one run at a time is possible (a second one is refused at once).

```bash
./verify.sh quick                 # small change: static checks + unit tests + build + CE limits + fast suite (~3 min)
./verify.sh                       # standard: the default after changing the daemon or the server patch (~30 min)
./verify.sh full                  # before a release, after a CE version bump, after touching the file format or the protocol (~75 min)
./verify.sh soak --minutes 60     # random faults for a long time + memory check
./verify.sh asan upgrade          # chosen stages (--list: the stages of every level)
./verify.sh chaos --seed 12345    # a failed chaos test again with the same seed
```

| Stage | What it checks | quick | standard | full |
|---|---|:-:|:-:|:-:|
| `static` | `VERSION`, `CHANGELOG.md` and `patches/ce-xdr.patch` (= the diff of the server tree, applies to a clean CE source) agree; scripts and compose files parse; **every daemon directive is in both READMEs and in the packaged sample configuration**; the English and Korean documents (README, DESIGN) have the same structure; the tests collect | ● | ● | ● |
| `unit` | The daemon builds without warnings (`-Werror`); 3 unit tests (transport, configuration parser with 159 checks, codec fuzzer with 2 seeds) under ASan/UBSan/LSan; **every line of the packaged sample configuration and every bed configuration really loads** (`--check-config`) | ● | ● | ● |
| `build` | Server, daemon and test images are built from this tree; the images report `VERSION`; the server tree that was built equals the patch file | ● | ● | ● |
| `limits` | **A cluster beyond the CE limits**: 9 servers with 9 mesh seeds, 3 namespaces and 4 TiB per node (sparse files, RF 2 → 1 TiB of unique data) form one cluster and all three namespaces take reads and writes. As a control, stock CE refuses the same configuration for the seeds, for the namespaces and for the storage, each alone, and starts when all three are within its limits (when the stock CE image exists; always in `full`). In `full` also **the way out of a stock CE cluster of 8**: a ninth node is refused and the eight are left alone, the eight are replaced by this server one at a time, then nodes nine and ten join - every record is there at each step | ● | ● | ● |
| `single-fast` / `single` | The suite on the single-node bed (fast tests only / everything: incl. the 75-second partition and one chaos round) | ● | ● | ● |
| `cluster` | The whole suite on the 3+3 node bed (incl. Prometheus rule evaluation and one chaos round) | | ● | ● |
| `asan`, `tsan` | The daemon built with ASan+UBSan+LSan / TSan runs the whole single-node suite and the chaos test. There must be no report and every daemon must exit with 0 | | ● | ● |
| `chaos` | 3 more rounds of the chaos test on each of the two beds | | ● | ● |
| `memory` | Daemon memory, fds and threads and the server heap do not grow while the same work is repeated 6 times | | ● | ● |
| `cluster6` | The whole suite on the 6+6 node bed | | | ● |
| `cluster10` | The whole suite on the 10+10 node bed (3 namespaces) - replication, faults, node restarts and chaos on clusters beyond CE's 8 nodes and 2 namespaces | | | ● |
| `asan-cluster`, `tsan-cluster` | Sanitizer daemons on the cluster bed (direct apply, handoff paths) | | | ● |
| `upgrade` | **Rolling upgrade under write load** from the previous release and from the last tag to this tree (old configuration files kept) | | | ● |
| `storage` | Adopting a stock CE data file, turning XDR off and on again, stock CE refusing the file of an XDR namespace, this server reading a file written by the previous release | | | ● |
| `perf` | `run_performance.sh --quick` - fails when more than 25% slower than the worst of the last 8 runs | | | ● |
| `packages` | Packages for the 4 distros + install test in a clean container | | | ● |

The chaos test (`tests/chaos.py`) injects random faults while writer threads at both DCs keep doing put / bin delete / remove / replace: daemon pause, SIGKILL and restart; the link between the DCs blocked, delayed or lossy; a node stopped or killed and brought back (cluster bed); a cold start of the persistent server (single-node bed). At the end all faults are lifted and an **oracle** decides.

- **Keys written by one DC only**: from the operations that were acknowledged, the writer knows the record's final content exactly. Both DCs must hold exactly that (catches loss, reverts and resurrection of deleted records).
- **Keys written by both DCs**: the two DCs must be equal, and every bin must be "the last thing one of the two DCs did to that bin" (LWW must not invent a value or bring back an old one).
- An operation that got no answer (node stopped, timeout) is repeated until it is acknowledged. All operations are idempotent, and the pause before a retry is longer than the client timeout, so the first attempt cannot be applied after the retry.
- The oracle itself is tested (`test_chaos_oracle.py`: it does catch a record changed behind its back, a resurrection, an invented value and a difference between the DCs).
- The schedule comes from one seed. On failure the seed, the violating keys and their recent operations are printed. Run it again with `CHAOS_SEED`, `CHAOS_SECONDS`, `CHAOS_ROUNDS`.

Parts can also be run by hand on a bed.

```bash
docker run --rm -u $(id -u):$(id -g) -v $PWD:/repo -w /repo/daemon aerospike-ce-xdr-devbuild make check   # unit tests + fuzzer
docker compose --profile test run --rm -e CHAOS_SEED=12345 tests pytest -s test_zzz_chaos.py              # chaos test
docker compose --profile test run --rm -e MEM_CYCLES=6 tests pytest -s test_zzz_memory.py                 # memory check
docker compose -f docker-compose.yml -f tests/san/single-asan.yml up -d      # ASan daemons (first: make SAN=asan in daemon/)
tests/upgrade/upgrade.sh prev         # previous release → this tree (a git ref such as v8.1.2.5 works too)
tests/upgrade/storage.sh stock        # adopt | xdr-off | stock | old-file
tests/limits/limits.sh --stock --grow # 9 nodes beyond the CE limits + the stock CE control + stock CE 8 nodes → 10 nodes
B="-f docker-compose.cluster.yml -f docker-compose.cluster6.yml"             # 6-node bed (cluster10.yml: 10-node bed)
docker compose $B --profile monitoring up -d --wait && docker compose $B --profile test run --rm tests
```

## 3. How it works

The details are in [docs/DESIGN.md](docs/DESIGN.md). In short:

- **Versions and merging**:
  - The global version is **(LUT, src-id)** per bin; the LUT is an HLC (`max(now, previous lut + 1)`).
  - A bin from the remote DC is applied only when its stamp is larger. Applying is idempotent and independent of order.
  - A delete leaves a delete floor (`__xdr_floor__`) and a tombstone, so an old write that arrives late cannot bring the record back.
  - The TTL is LWW by the record's LUT (shortening a TTL replicates too).
- **Server patch** (22 files):
  - a change ring per namespace (master writes only)
  - control commands on loopback only (PULL, READ_META, SCAN, SET_SAFE_LUT, STATUS, CLUSTER)
  - bin-level LWW and tombstones
  - a tomb raider driven by the safe-LUT
  - the XDR state restored at a cold start of persistent storage
  - no CE build limits (256 nodes, 32 namespaces, no storage limit per node - section 3.2)
- **Daemon**:
  - shipper: ring → READ_META → BATCH (delta, pipelining, several streams, TLS + zstd)
  - receiver: applies concurrently from an apply pool (directly on the partition's master)
  - publisher: cluster view, progress records, safe-LUT
  - metrics: Prometheus `/metrics`
- **LST and recovery**: the LST is the line "every change earlier than this has been applied". In these cases everything after the LST is SCANned and shipped again:
  - restart of the daemon or the server
  - ring overflow
  - a failed send
  - a large backlog
  - a partition taken over

  An outage takes the same path however long it lasts.
- **Clusters**:
  - A node's daemon ships only the changes its node is master for.
  - Progress is shared in the set `_ce_xdr`.
  - When a node dies, the new master scans the partitions it took over, from the cluster floor.
  - A tombstone is removed only after every node of both clusters has applied it (safe-LUT).

### 3.1 Configuration

**Server (`aerospike.conf`)**

```
xdr { src-id 1 }                      # 1..255 per DC, different in every DC
namespace test {
    conflict-resolve-writes true      # makes this namespace a CE XDR namespace
    xdr-tomb-raider-period 5          # seconds (default 120)
    storage-engine memory { ... }     # device and memory + file (persistent) work too - "Persistent storage" below
}
```

The size of the change ring is set by the server environment variable `CE_XDR_RING_ENTRIES` (default 4,194,304 entries, 112 MiB per namespace). The compose files set it explicitly; with the packages it goes into `/etc/sysconfig/aerospike`. A lag larger than the ring is covered by SCAN.

The server refuses to start when
- there is an XDR namespace but no `src-id`
- an XDR namespace has eviction configured (`evict-indexes-memory-pct`, `evict-used-pct`)

The `conflict-resolution-policy` of an XDR namespace is fixed to `last-update-time` whatever the configuration says (start-up log `CE XDR enabled - src-id N, conflict-resolution-policy last-update-time`), so that the version written later also wins in migrations inside a cluster (section 3.2).

**Persistent storage** (`storage-engine device`, `storage-engine memory { file ... }`): when a node restarts (cold start), the XDR state comes back from the file together with the records - who wrote a record (XDR write or not), the bin stamps and the delete cemeteries. The data and the cluster epoch record are still there, so the other DC does not resend everything, and this node's daemon ships only the changes after its checkpoint again (`test_server_cold_start_keeps_xdr_state`). For the caveat about cemeteries that were already collected, see section 6.

**Large records**: the server cuts a READ_META response at about 8 MiB (+ one record) and the daemon asks again for the digests that were not read. A batch therefore stays at a few MiB whatever `batch-records` is, and shipping does not stall on large records (up to the maximum record size). The sum of the batches waiting for an ack is limited to 64 MiB as well.

**Daemon (`aerospike-ce-xdr.conf`)**

| Directive | Default | Meaning |
|---|---|---|
| `dc-name`, `namespace` | required | A DC name (also the name in `peer`) is up to 63 characters of letters, digits, `_` `-` `.`; a namespace up to 31 |
| `aerospike` | 127.0.0.1:3000 | The local node (must be loopback) |
| `listen` | 0.0.0.0:3100 | Address for peer connections |
| `admin-listen` | 127.0.0.1:3101 | Admin port for STATS/PAUSE (`off` disables it). With TLS off, the peer port takes admin requests too (compatibility). |
| `peer <name> <host:port>[,<host:port>...]` | ≥1 | The aerospike-ce-xdr daemons of the remote DC - list **every node of the remote cluster**. It connects to one and moves on to the next on failure. |
| `lst-margin-ms` | 2000 | Margin for writes that have not reached the ring yet |
| `pull-interval-ms` / `pull-max` | 20 / 20000 | |
| `batch-records` | 500 | Upper bound on the records of a READ_META and a BATCH (≤2000). With large records the server's response budget (about 8 MiB) cuts first |
| `max-inflight-batches` | 64 | Batches that may be sent to a peer without an ack (pipelining). 128..256 across an ocean |
| `apply-threads` | 32 | Workers (local connections) of the receiving apply pool |
| `scan-catchup-min-backlog` | 200000 | When the ring backlog exceeds max(this, number of records), catch up by SCAN (0 disables it) |
| `heartbeat-ms` / `checkpoint-ms` / `safe-lut-period-ms` | 1000 | |
| `lag-alarm-ms` | 60000 | Beyond it an `ALARM` is logged (tombstones are kept meanwhile) |
| `stats-log-ms` | 10000 | Interval of the status summary in the log |
| `scan-pids-per-request` | 64 | Unit of a recovery SCAN |
| `peer-timeout-ms` | 10000 | send/recv timeout of a connected link (detects a black hole). An incoming connection must finish the TLS handshake and HELLO within this time (1000..3600000) |
| `connect-timeout-ms` | 3000 | |
| `reconnect-max-backoff-ms` | 1000 | |
| `metrics-listen` | 0.0.0.0:9146 | Address of the Prometheus `/metrics` (`off` disables it). Chosen not to collide with the default port of the official aerospike-prometheus-exporter (9145). |
| `handoff-grace-ms` | 30000 | When the master changed and some changes can no longer be shipped from here, the daemon keeps its LST below them for this long, until the new master has taken its recovery point |
| `departed-safe-grace-ms` | 60000 | How long the LST of a node that left the cluster still counts in the safe-LUT |
| `departed-retain-ms` | 3600000 | How long the LST of a node that left counts for the recovery starting point and its record is kept. After that the record is removed |
| `ship-local-bins-only` | false | true ships only bins of local origin (saves bandwidth). But a touch on a record that has only bins of remote origin, and the restoration of a record that expired on one side, become incomplete. |
| `peer-key <dc> <key file> [<key file> ...]` | none | The key shared with that DC (32 bytes, 64 hex characters, `aerospike-ce-xdr --gen-key`). With it the link is TLS 1.3 PSK (section 3.3). The first key is used to connect; every listed key is accepted (key rotation) |
| `tls-cert` / `tls-key` / `tls-ca` | none | Certificates (optional). With all three, peers without a `peer-key` are connected by mutual TLS. With only some of them the daemon refuses to start |
| `tls-min-version` | 1.3 | Only certificate links can allow `1.2` (ECDHE+AEAD only). PSK is always 1.3 |
| `tls-name <dc> <name>` | DC name | With certificates: the DNS SAN/CN that DC's certificate must carry |
| `peer-allow <cidr>[,...]` | all | Accept peer connections from these ranges only (optional; usually done in the server's firewall) |
| `max-connections` | 1024 | Upper bound on concurrent peer connections (8..65536). Above it a connection is closed at once and counted in `inbound_rejected_total{reason="limit"}` |
| `compression` / `compression-level` | zstd / 3 | `off` disables compression. Used only when both sides have it on |
| `delta-ship` | true | Leaves out the bins the remote already has and ships only the changed ones (section 3.3) |
| `peer-streams` | 2 | Parallel TCP (TLS) connections per peer. 4..8 across an ocean |
| `tcp-buffer-bytes` | 0 | SO_SNDBUF/SO_RCVBUF (0: kernel autotuning) |
| `tcp-congestion` | default | e.g. `bbr` |
| `apply-direct` | true | Writes a received record directly on the partition's master node. false: on the local node (the server proxies) |
| `log-level` | info | debug / info / warning / error |

### 3.2 Running a cluster (example: 6 nodes per DC)

**Deployment**: one daemon as a sidecar on every node (it connects to its own node over loopback). Every node of a DC uses the same `aerospike.conf` (same `src-id`) and the same `aerospike-ce-xdr.conf`. `peer` lists every node of the remote DC.

```
# aerospike-ce-xdr.conf of DC1 in a 6-node cluster (the same on all 6 nodes)
dc-name    dc1
namespace  test
peer dc2 dc2-n1:3100,dc2-n2:3100,dc2-n3:3100,dc2-n4:3100,dc2-n5:3100,dc2-n6:3100
```

**Behaviour**:

| Situation | What happens |
|---|---|
| Normal operation | Each node records **only the writes it executed as master** in its change ring, and its own daemon ships them. Replicas record nothing, so a record is shipped **once** whatever the RF. With 6 nodes, 6 daemons share the shipping. |
| Receiving | Each of the 6 remote daemons connects to one daemon of this DC (spread by node-id). A received write is applied **directly on the partition's master node**. The daemon refreshes its partition map every second from `peers-clear-std` and each node's `replicas:max=1`. When the master is unknown or unreachable, the write goes to the local node (the server proxies). |
| Shared progress | Every second each daemon writes its LST into a shared record in `_ce_xdr`, one bin per node. **Cluster LST** = the minimum of the LSTs of all current nodes. When a node has no daemon the cluster LST counts as unknown and tombstone collection stops (ALARM). |
| Node failure | A replica becomes master at once. The new master's daemon **scans the partitions it took over from the cluster LST (including the dead node's last record)** and ships them (handoff recovery). The changes the dead node had not shipped are on the replica, so nothing is missed. Until the scan is done the daemon holds its own LST at that point. |
| Migration (node added, ...) | The node that gained a partition does the same handoff recovery. The node that lost it keeps shipping the changes it had recorded. For those it can no longer ship because the record is already gone, it keeps its LST below them for `handoff-grace-ms`, so that the new master's recovery point covers them. |
| Tombstone collection (safe-LUT) | `min(this cluster's LST, the peer cluster's LST as told by heartbeat)`. A tombstone is removed only when the daemons of all nodes here have shipped up to that point and all nodes of the remote cluster have as well. |
| Node restart | The cluster epoch is unchanged, so the remote side does not resend everything. The restarted node's daemon recovers its master partitions from the cluster's lowest point. |
| A persistent node returns with old copies | Inside a cluster, too, **the later write wins**. An XDR namespace has its `conflict-resolution-policy` fixed to `last-update-time` (whatever is configured; a dynamic change is refused as well). With the stock default `generation`, a record that was deleted, had its cemetery collected and was created again while the node was away would lose the migration to the returning node's old copy (which has the larger generation), and this DC alone would go back to the old value (`test_node_returns_with_older_copies`). |
| The whole cluster loses its data | The cluster epoch record is gone and a new epoch is made. All remote daemons resend everything (`resync_all`). |

**Operational recommendations**:
- Run the daemon on **every node**. Changes a node without a daemon is master for are not shipped, and tombstones are not collected (alert `CeXdrNodeNotReporting`).
- `src-id` is per DC: **the same on the nodes of a DC, different between DCs**.
- **RF ≥ 2**. With RF 1, the changes a node had not shipped yet die with it.
- **Restart time of nodes with persistent storage**: in CE a restart is always a cold start and takes minutes or more with a lot of data. If a node is away for longer than `departed-safe-grace-ms` (default 60 s), a record that was deleted and whose cemetery was collected meanwhile comes back from the returning node's old copy (section 6). Set it comfortably longer than a restart takes (cemeteries are not collected and pile up during that time). A record that was deleted and then created again keeps its new value whatever this setting is.
- **Pin the `node-id`** (`service { node-id ... }`). When the node-id changes, the record of the old ID holds the recovery starting point down for `departed-retain-ms` (1 hour). That is not a correctness problem; scans are just that much larger.
- The daemons' port 3100 must be open between the nodes of the two DCs. Open the metrics port 9146 to Prometheus only and the admin port 3101 to the operations network only (default: loopback).
- For direct apply (`apply-direct`) every daemon must be able to reach **the service port (3000) of the other nodes of its DC** (the address clients connect to).

**Cluster size, namespaces, storage (no CE limits)**: the limits of the Community Edition are compile-time constants of the server build. The server patch raises them (since 8.1.2.5-4).

| | Stock CE | This server |
|---|---|---|
| Nodes in a cluster (also the number of `mesh-seed-address-port` lines) | 8 | 256 |
| Namespaces | 2 | 32 |
| A node's storage - "unique data" = the sum over its namespaces of `device or file size ÷ (2 × RF)`. It is the **configured size**, not the amount of data, and it is checked at start | 5 TiB ÷ 8 = 640 GiB (2.56 TiB of devices with RF 2) | no limit |

- **Go beyond a limit only after every node of the cluster runs this release.** A node of an earlier release or of stock CE ignores a ninth node (log: `exceeding maximum supported cluster size 8`). That node does not get into the cluster; the eight and their data are left as they are. Such a node does not even start with 9 or more seed lines, 3 or more namespaces or storage above the limit. Nodes of this server form one cluster with nodes of the earlier release and with stock CE nodes that have no XDR namespace, so getting here is a rolling change (section 8; `limits.sh --grow` checks a stock CE cluster of 8 being replaced node by node and then grown to 10).
- **There is no way back from beyond a limit.** A cluster of more than 8 nodes, or a node with 3 or more namespaces or more storage than the limit, cannot be run by an earlier release or by stock CE.
- **What CE does not have, it still does not have**: rack awareness, uniform balance, compression, fast restart. A restart is always a cold start that reads the whole device, so the more data a node holds the longer a restart takes ("Restart time of nodes with persistent storage" above).
- **Memory**: a node uses 40..65 MB more (measured: +39 MB of server heap with one namespace, +64 MB of resident memory with two; the per-partition tables become 256 nodes wide).
- **One daemon replicates one namespace** - the `namespace` of its configuration. The other namespaces do not cross between the DCs (checked on the 10-node bed). Replicating several namespaces from one node (several daemons) has not been verified.
- Verified up to 10 + 10 nodes, 3 namespaces and 4 TiB of configured storage per node (sections 4 and 6).

### 3.3 WAN and security (between IDCs across an ocean)

The link between the daemons is assumed to cross the Internet or a submarine cable.

**Security**

**The default is a pre-shared key (PSK).** One 32-byte key per DC pair in the configuration of both sides, and that is all. No CA, no certificates to issue, nothing that expires. The run-time cost is that of certificates (authentication happens once per connection, the data is encrypted with the same AES-GCM).

```bash
aerospike-ce-xdr --gen-key > /etc/aerospike-ce-xdr/dc1-dc2.key    # made once; the same file on every node of both DCs
chown root:aerospike-ce-xdr /etc/aerospike-ce-xdr/dc1-dc2.key && chmod 640 /etc/aerospike-ce-xdr/dc1-dc2.key
```
```
# nodes of dc1                                          # nodes of dc2
peer     dc2 dc2-n1:3100,dc2-n2:3100                    peer     dc1 dc1-n1:3100,dc1-n2:3100
peer-key dc2 /etc/aerospike-ce-xdr/dc1-dc2.key          peer-key dc1 /etc/aerospike-ce-xdr/dc1-dc2.key
```

| Threat | Answer |
|---|---|
| Eavesdropping, tampering | **TLS 1.3** (PSK + ECDHE, AES-128-GCM or ChaCha20-Poly1305). A key that leaks later does not open past traffic (ECDHE). Compression, renegotiation and session tickets are off. |
| A fake DC, a man in the middle | Only a side that has the key can finish the handshake (both directions). The receiver accepts a connection only when the DC of the key that authenticated it is the DC claimed in HELLO. Keys are per DC pair, so the key of another pair cannot be used to impersonate. |
| A DC that is not configured | A HELLO from a DC that is not in `peer` is refused. |
| Scans, connection floods | Restrict IP ranges in the **server's firewall** (nftables/iptables, cloud security groups): open 3100 to the addresses of the remote DC's nodes only. The daemon's `peer-allow` is optional. A connection without the key is dropped in the handshake and counted in `inbound_rejected_total{reason="tls"}` (alert `CeXdrConnectionsRejected`). |
| Exposed admin commands | STATS/PAUSE are accepted on `admin-listen` only (default 127.0.0.1:3101). With TLS on, the peer port refuses admin requests. |
| Running in plaintext by mistake | A plaintext link is logged as `PLAINTEXT` at start, `peer_link_tls` is 0 and the alert `CeXdrPeerLinkInsecure` fires. |

**Key rotation (no downtime)**: make a new key file, then in both DCs go through ① `peer-key dc2 old.key new.key` (connects with the old key, accepts both) → ② `peer-key dc2 new.key old.key` → ③ `peer-key dc2 new.key`, restarting the daemons at each step. At every step each side accepts the other's key, so the link stays up. If it drops for a moment during a restart, shipping resumes from the LST. The key identifier (sent before HELLO) is the first 8 bytes of the key's SHA-256 and does not reveal the key.

**The trade-off**: the two DCs share the key, so a key file that leaks from one DC allows impersonating both sides of that pair. With certificates only the side that leaked can be impersonated. File permissions (0640), the firewall and key rotation reduce the risk.

**Certificates (optional)**: with an in-house PKI use mutual TLS through `tls-cert`/`tls-key`/`tls-ca` (+ `tls-name`). A peer with a `peer-key` is connected by key, one without by certificate. The sender checks that the other side's certificate chains to the CA and carries that DC's name as a DNS SAN/CN; the receiver checks that the DC name in HELLO is in the client certificate. `tools/gen_certs.sh <dir> dc1 dc2` makes a private CA and a certificate per DC.

**Keeping the traffic small**

| Step | What it does |
|---|---|
| delta | Bins the remote already has are not sent. The remote has (a) every stamp below the cluster LST and (b) the record states this daemon shipped and got acked (an ack cache per record, invalidated when the cluster changes or the remote loses data). Only this DC's bins above that are sent. Change 1 bin of 20 and 1 bin travels. |
| need-full | When a delta arrives and the record is not there at the remote (expired, lost, ...), the server refuses it and the remote returns the digest in the ack. The sender ships that record again with its full state, and only then advances the LST. |
| Packing | Protocol v3: varints; within a batch the LUT as the difference from the previous record, a bin's LUT as the difference from the record's LUT, integer values as zigzag varints. Bins of the same origin omit the src. |
| Compression | One zstd stream per direction of a connection (window 8 MiB). It is flushed per frame, so latency does not grow, and the set / bin names and values of earlier batches serve as a dictionary. Frames below 128 B are not compressed. |

**Links with a long delay (RTT 150..300 ms)**

- Throughput ≈ window ÷ RTT. The window is `peer-streams × max-inflight-batches × batch-records`. Recommended across an ocean: `peer-streams 4..8`, `max-inflight-batches 128..256`.
- On long links with packet loss BBR is far better than CUBIC: `modprobe tcp_bbr`, then `tcp-congestion bbr` (or sysctl `net.ipv4.tcp_congestion_control=bbr`). Raise the kernel's window limits as well: `net.core.rmem_max`/`wmem_max` = 64 MiB, the max of `net.ipv4.tcp_rmem`/`tcp_wmem` = 64 MiB.
- When one stream breaks, the whole link reconnects and everything after the LST is shipped again (harmless with LWW). Heartbeats travel on every stream, so the receiver does not drop a quiet one after `peer-timeout-ms`.

**Upgrading (protocol v2 → v3)**: a receiver accepts v2 and v3; a sender uses v3 only. When the DCs are upgraded one at a time, the direction from the upgraded DC to the one not yet upgraded pauses until that one is up, then catches up from the LST (no loss). TLS must be turned on at both sides together; with one side only, the link between them does not connect.

## 4. Test results

Both beds run the peer link with **TLS 1.3 + zstd + 2 streams + delta**. The single-node bed uses a **pre-shared key** (2 keys, including the rotation path), the cluster bed **certificates** (`config/*/aerospike-ce-xdr.conf`).

- Single-node bed: `docker compose --profile test run --rm tests` gives **57 passed** (about 230 s). It runs the 46 common tests and the 11 for the single-node bed, and skips the 17 for the cluster bed, the 2 for the 10-node bed and the memory check. DC1 is a `device` file (persistent), DC2 the memory engine.
- Cluster bed: `docker compose -f docker-compose.cluster.yml --profile test run --rm tests` gives **63 passed** (about 390 s; about 2 minutes with `-m "not slow"`). It runs the 46 common tests and the 17 for the cluster bed on 3 nodes with RF 2, and skips the 11 for the single-node bed, the 2 for the 10-node bed and the memory check. DC1 is memory + file (persistent), DC2 the memory engine. About 2/3 of the received records were written directly on another node, the master (`apply_route_total`).

`./verify.sh full` (section 2.1) runs all of it, including what is outside the suite, in one go. These are the results of 8.1.2.5-4 (2026-12-08, `logs/verify/`).

| Stage | Result |
|---|---|
| Static checks | `VERSION` = CHANGELOG = patch file = server tree; the patch applies to a clean CE 8.1.2.5 source; every daemon directive is in the README and in the packaged sample configuration; 77 tests collected |
| Unit tests (ASan + UBSan + LSan) | Transport, configuration parser with 159 checks, codec fuzzer with 2 seeds (each 20,000 batch round trips + 800,000 decodes of mutated input) pass. 0 warnings in the `-Werror` build |
| CE limits (`limits`) | A cluster of 9 nodes with 3 namespaces and 1,024 GiB of unique data per node (CE limit: 640 GiB) forms and all three namespaces take reads and writes. Control: stock CE refuses to start on the same configuration for the 9 seed lines, for the 3 namespaces and for the storage, each alone. A stock CE cluster of 8 nodes (holding data) replaced by this server one node at a time, then grown to 10 - every record checked at each step. While stock nodes remain, a ninth node does not get in and the eight are not affected |
| Single-node bed | 57 passed |
| Cluster bed (3 + 3) / 6-node bed (6 + 6) | 63 passed / 63 passed |
| 10-node bed (10 + 10, 3 namespaces) | 65 passed - the whole suite (incl. the 75-second partition, node restarts and chaos) and `test_limits.py` |
| The whole suite with ASan + UBSan + LSan daemons (incl. the 75-second partition and chaos) | Single-node 57 passed, cluster 63 passed. No reports, every daemon exits with 0 (the leak check at exit passes) |
| The whole suite with TSan (data race) daemons | Single-node 57 passed, cluster 63 passed. No warnings, exit code 0 |
| Chaos test (extra rounds) | 3 rounds on the single-node bed (about 20,000 operations and 10..11 faults per round), 3 rounds on the cluster bed (about 40,000 operations per round) - 0 oracle violations. Each of the 8 suite runs above includes one more round |
| Memory (6 cycles; each writes, deletes and collects 10,000 new keys + 30 records of 400 KB) | Daemon steady at 29..30 MB, 48 fds, 43 threads. Server heap after warm-up: +1 MB with the memory engine, +3 MB with the device engine. With 24 cycles the daemon stays the same and the server heap stops growing at about 6 cycles (memory) and 15 cycles (device) (section 6, "Memory") |
| Daemon resident memory right after receiving large records (700 KB × 450) | 33.7 MB (before the allocator thresholds were pinned, 180 MB stayed - section 6, "Memory") |
| Rolling upgrade (under write load, one node at a time) | `8.1.2.5-3` → `8.1.2.5-4` and `8.1.2.5-2` → `8.1.2.5-4`: pass; the DCs replicate while the versions are mixed. `8.1.2.5` → `8.1.2.5-4`: pass; no replication while mixed, caught up after both DCs are upgraded. In all three the oracle holds for the 4 phases and the regression suite after the upgrade passes (25 passed) |
| Data files | Adopting a stock CE file, turning XDR off and on again, stock CE refusing to start, reading a file written by an earlier release (`8.1.2.5-2`) - 4 scenarios pass |
| Performance (`--quick`) | No regression against the recent runs (steady, 20,000/s in each direction: lag p50 2.6 ms, p99 20 ms) |
| Packages | 8 packages for 4 distros built; install test in a clean container passes |

The whole run took 75 minutes (128-core host, image caches warm). Building this verification found and fixed one product defect - stock CE started on the data file of an XDR namespace and served old data (section 6, "Going back to stock CE"; solved with a mark on the device).

| File | What it verifies |
|---|---|
| `test_replication.py` | Both directions, all types (int/str/unicode/float/bytes/list/map/bool/GeoJSON), user key, bin merge, bin delete, increment/CDT, **no ping-pong**, reserved bin refused, 2,000 records, **450 records of 700 KB (315 MiB) in one burst** |
| `test_conflicts.py` | Different bins changed at both sides during an outage → both kept; the same bin → latest value; created at both sides at once; deletes replicate; delete → later update kept; update → later delete wins; **no resurrection by an old write**; re-creation; replace; replace with a concurrent update; bin delete races; TTL and touch replicate; expiry |
| `test_convergence.py` | 1,500 records at each side with random put / bin delete / remove / replace at the same time (also with an outage) → the full dumps of the two DCs are equal |
| `test_ttl_outage.py` | A touch on a record of remote origin replicates; **one side updates while the record expires at the other → all bins restored**; expired at both sides → stays gone; **shortening a TTL replicates**; bin update during an outage vs a later touch → the later TTL wins; **read-touch (a TTL extended by a read) replicates** |
| `test_wan.py` | The link has TLS, compression and 2 streams; **heartbeats on every stream**; **a large frame before HELLO is refused**; **a silent connection is dropped after `peer-timeout-ms`**; **a plaintext connection is refused**. PSK bed: a proper PSK handshake (TLSv1.3); **the second key, for rotation, is accepted too**; **a wrong key and an unknown key identifier are refused**; **a key used under another DC's name is refused**; a certificate client is refused. Certificate bed: **an unknown CA is refused**; **the server certificate's name is verified**; **DC1's certificate cannot impersonate DC2**; a DC that is not configured is refused; a proper handshake. Both: **changing 1 bin of 20, 30 times, ships 30 bins (delta)**; **a delta for a record that expired at the other side → need-full → fully restored**; compression saves 3× the bytes or more; partition map of 4096; (cluster) **direct apply on the master** |
| `test_zz_faults.py` | The tomb raider collects after the safe-LUT (both sides); **500 writes and deletes while the daemon is stopped → recovery from the checkpoint**; **a daemon stopped while shipping exits with 0 (threads cleaned up) → catches up after restart**; **cold start of the DC1 server (file storage) → records, XDR state and cemeteries restored, writes work in both directions, no full resend**; **DC2 server restarted (data lost) → DC1 restores everything, including the bins of DC2 origin** |
| `test_zz_cluster.py` (cluster) | **Deletes while a persistent node is away → still deleted in every copy when it returns, no resurrection after collection either (slow)**; **a persistent node away across delete, collection and re-creation returns with old copies → every copy has the new value (slow)**; the masters of the nodes sum to 4096; **a record is shipped once with RF 2 as well** (every node ships its share); **when one node is paused, every node's safe-LUT stays below that node's progress** (tombstones kept) → it advances after resume; **a master dies holding changes it has not shipped → the replicas take over and ship them (handoff recovery, including taking over a scan)**; a restart of a remote node is not a full resend (the cluster epoch is kept); the two DCs are equal after a node restart under load; **the "cluster stable" wait condition (`cluster-stable`) does not open before the returning node is filled again** (what the tests and the upgrade scenario wait for before taking the next node down); format and values of `/metrics`; **Prometheus scraping and alert rule evaluation** |
| `test_limits.py` (10-node bed) | **A cluster beyond the CE limits**: in both DCs the 10 nodes are one cluster, every node has master partitions (4096 in total) and its daemon ships them; **3 namespaces** are served by every node, and the two that are not replicated are written with RF 2 and do not cross to the other DC |
| `test_zz_partition.py` (slow) | **A real 75-second network partition** (iptables black hole, both directions): during it each side does about 33,000 writes, bin deletes, removes and replaces on the same keys. Checks detection in 10 s, the ALARM (lag > 60 s), **the two DCs fully equal within 1 second** after healing, and the lag back to normal. |
| `test_zzz_chaos.py` (slow), `chaos.py` | **Random faults + oracle** (section 2.1): while both DCs write, daemon pause / SIGKILL / restart, link block / delay / loss, node stop / kill (cluster) and server cold start (single-node) are mixed in by seed; after they are lifted every key is judged |
| `test_chaos_oracle.py` | The oracle does catch: a record reverted behind its back, a deleted record that came back, a value nobody wrote, a difference between the two DCs |
| `test_bed.py` | The bed runs **the version under test** (server and daemon); the XDR namespace is `last-update-time`; **the metrics the daemon exposes = the README tables = the alert rules = the Grafana dashboard** (fails when a name differs); every alert rule is in the README |
| `test_zzz_memory.py` (`MEM_CYCLES`) | **Daemon memory, fds and threads and the server heap do not grow** while reconnects, writes, bin deletes, replaces, large records, deletes and tombstone collection are repeated with new keys |

Verification that runs outside pytest:

| File | What it verifies |
|---|---|
| `daemon/tests/transport_test.cc` | Transport (ASan/UBSan): PSK and certificate handshakes and refusals, frame limits, deadlines, compression bombs |
| `daemon/tests/config_test.cc` | Configuration parser: defaults, ranges and requirements of every directive, key files and the `peer-key` / TLS rules, and **the packaged sample configuration and the beds' configuration files really load** |
| `daemon/tests/codec_fuzz.cc` | Codec fuzzer: batch round trips and decoding of mutated input (reproducible by seed) |
| `tests/upgrade/upgrade.sh` | **Rolling upgrade** (section 8): starts the bed with an earlier release (with that release's configuration files) and replaces the nodes by this tree one at a time under write load. The oracle judges every phase; the regression suite runs at the end |
| `tests/limits/limits.sh` | **CE limits** (section 3.2): 9 servers with 9 seeds, 3 namespaces and 4 TiB of files per node form one cluster and all three namespaces take reads and writes. `--stock`: stock CE refuses the same configuration for the seeds, for the namespaces and for the storage, each alone. `--grow`: a stock CE cluster of 8 → the ninth node is refused → replaced by this server one node at a time → grown to 10, all records checked at each step |
| `tests/upgrade/storage.sh` | **Data files**: adopting a stock CE file (`adopt`), turning XDR off and on again (`xdr-off`), stock CE refusing the file of an XDR namespace (`stock`), this server reading a file written by an earlier release and marking it (`old-file`) |

## 5. Performance tests (`run_performance.sh`)

`run_performance.sh` starts the test bed (`--rebuild` if needed) and runs `tools/perf.py` in the test container.

- **Results**:
  - `perf_results/<time>/`: `summary.md`, `summary.json`, a `*_timeseries.csv` per scenario (daemon metrics every second), `daemon.log`
  - `perf_results/history.csv`: one line per run, accumulated
- **Comparison with recent runs**: a key metric that is more than `--threshold` (default 25%) worse than **the worst** of the last 8 runs of the same scenario under the same conditions is marked `REGRESSION`, and the run ends with exit 3. Comparing with the last run only gives false alarms - the lag p99 under maximum-rate load (oneway) varies between 0.3 and 1.9 s from run to run on the same build. Exit 1 when the DCs do not converge.
- **Repeated runs**: `--repeat N --interval S` (`--repeat 0` repeats forever). cron example: `0 * * * * cd /home/docker_work/aerospike_xdr && ./run_performance.sh --quick >> perf_results/cron.log 2>&1`
- **Measuring lag**: every 20 ms the source DC writes `time.time_ns()` to a **new key**; the target DC is polled every 1 ms. Same host, so the same clock.
- **Convergence check**: at the end of every scenario the record counts of both sides and an order-independent checksum (digest + all bins) must be equal.
- **Fault injection**: applied inside the nodes' network namespaces only. It affects the traffic between the daemons only, never client traffic.
  - partition: iptables DROP
  - WAN delay: tc netem, on the traffic to the other DC only

Scenarios (`--scenarios`):

| Scenario | What it does |
|---|---|
| `steady` | Both DCs write at `--steady-rate` each (default 20,000/s). Shows the lag in normal operation. |
| `oneway` / `bidir` | DC1 only / both DCs write at maximum rate (sharing 300,000 keys). Shows the behaviour under overload. |
| `wan_steady` / `wan` | The same loads with a WAN RTT (`--wan-rtt-ms`, default 50 ms). |
| `partition` | Both sides write at 5,000/s each during **a real 75-second black hole**, then it heals → reconnect and convergence times. |
| `partition_heavy` | The same at maximum rate. That exceeds the ring of 4M, so the SCAN catch-up path is taken. |

### Results (2026-12-07, `--full`, one host with 128 cores, 1 node per DC, memory engine, 100 B values)

| Scenario | Writes | Replication lag p50 / p99 | Drain after the load | Converged |
|---|---|---|---|---|
| steady (20,000/s × 2 DCs) | 40,000/s | **2.4 ms / 10 ms** | 0.01 s | ✅ |
| wan_steady (RTT 50 ms) | 40,000/s | **120 ms / 354 ms** | 0.18 s | ✅ |
| oneway (maximum) | 364,000/s | 3.2 s / 3.5 s | 1.7 s | ✅ |
| bidir (maximum) | 660,000/s | 3.1 s / 3.6 s | 2.5 s | ✅ |
| wan (maximum, RTT 50 ms) | 160,000/s | 10.0 s / 12.2 s | 1.6 s | ✅ |

| Partition scenario (real black hole of 75 s) | Writes during the outage | Detected | Reconnected | **Converged after healing** |
|---|---|---|---|---|
| partition (5,000/s × 2 DCs) | 750,000 | 10.1 s | 0.8 s | **6.2 s** ✅ |
| partition_heavy (maximum) | **56.78 million** | 10.6 s | 0.8 s | **6.8 s** ✅ |

- Under overload, where writes exceed the shipping capacity (360,000..660,000 updates per second on the same 300,000 keys), the lag stays at about 3 seconds, because scan catch-up ships each key once; when the load ends the backlog drains within seconds.
- **After an outage of more than a minute the DCs converge without data loss.** During the outage the LST stands still and the safe-LUT with it, so tombstones are kept, and after 60 seconds an `ALARM` is logged. After healing the changes since the LST are shipped from the ring (within 4M) or by SCAN (beyond the ring) and merged by LWW. The path is the same however long the outage lasts; the time is proportional to the **number of records** changed during it (not the number of writes).
- **Cluster (3 nodes per DC, RF 2)**: `steady`, `oneway` and `bidir` for 30 seconds each (`perf_results/cluster/`).

  | Scenario | Writes | Replication lag p50 / p99 | Converged |
  |---|---|---|---|
  | steady (20,000/s × 2 DCs) | 40,000/s | 7.4 ms / 19.7 ms | ✅ |
  | oneway (maximum) | 77,000/s | 6.4 ms / 15.3 ms | ✅ |
  | bidir (maximum) | 109,000/s | 8.9 ms / 17.1 ms | ✅ |

  - No backlog builds up even at maximum load, because three daemons share the shipping.
  - The write ceiling came from RF 2 replication and the single load generator.
  - The lag is a few ms higher than with single nodes: one proxy hop at the receiver (2/3 of the nodes) and the replica writes.
- The history of improvements is in `perf_results/history.csv`, in the order baseline → pipelined → concurrent-apply+scan-catchup → v1-full.
  - WAN throughput: 9,000 → 58,000 rec/s (pipelining)
  - lag p99 under overload: 23 s → 3.5 s (apply pool and scan catch-up)
  - reconnect after a partition: 4.7 s → 0.8 s

### 5.1 Long outages (60 minutes or more) (`--long-outage`)

**It does not really wait 60 minutes.** What a long outage does depends on the **amount of change** that piled up and on the **records that expired** meanwhile, not on the time that passed. Neither the daemon nor the server has a timer that "gives up after an hour". So `tools/long_outage.py` compresses the time.

- A real iptables black hole for `--long-outage N` minutes (default 4).
- Meanwhile each DC gets an hour's worth of mixed load (`--long-workers` × `--long-rate`): 40% updates, 15% updates that extend the TTL, 10% deletes, 7% bin deletes, 6% touches, 10% counters, 12% short-TTL records that expire during the outage.
- TTLs are shortened to the length of the outage, so part of the seeded records **really expire during the outage**.
- The servers are restarted with a small ring (`--long-ring`, default 262,144), so the **ring overflow → SCAN catch-up** path is always taken - in a real one-hour outage a production load overflows the ring of 4M as well. The default ring is restored at the end.
- Lag, connection state, objects, tombstones and memory are recorded every 30 seconds (`perf_results/long-outage-<time>/timeseries.csv`). After healing these are checked:
  - convergence: record counts and checksum
  - equal TTLs: a sample of 2,000 records
  - tombstone collection
  - lost counter increments

Result (2026-12-07, 4-minute outage, 6,000 ops/s per DC, 100,000 seeded records):

| Item | Value |
|---|---|
| Operations during the outage | **1.44 million** per DC (= 400 ops/s per DC for 60 minutes) |
| Expired during the outage | about 101,000 per DC |
| Lag / tombstones just before healing | 242 s / about 15,000 per DC |
| Ring backlog | 1.39 million > ring of 260,000 → **SCAN catch-up** (170,000..240,000 changed records, 3.3 s) |
| Reconnect / **convergence** | 0.8 s / **6.1 s after healing**, 222,000 records equal ✅ |
| TTL mismatches | **0** of 1,715 |
| Tombstone collection | 0 left 5 s after convergence |
| Counters | of 288,000 increments at both sides, **144,000 lost** (one side's share; a limit of LWW) |

With a longer outage:
- **Recovery time** is proportional to the **number of distinct records** changed during the outage, not the number of writes. SCAN ran at about 70,000 rec/s on this host. 10 million changed records, for example, take minutes; with a large WAN RTT the throughput ceiling of section 5 applies.
- **Daemon memory does not grow.** Nothing is queued during the outage; recovery SCANs what is after the LST. The LST is checkpointed, so it is the same if the daemon restarts during the outage.
- **Tombstones are kept for the whole outage**, because the safe-LUT stands still. Memory grows with the **number of distinct keys** deleted during the outage: a record delete leaves 64 B of index and one floor bin. There is no time-based forced collection like `xdr-bin-tombstone-ttl`, so deletes do not come back even after an outage of days. In return, **with many deletes it can grow up to stop-writes**, so watch the memory (`ALARM` log, the `tombstones` metric).
- If the other DC is **lost for good**, tombstones are not collected until a new DC is attached and the full resync (remote epoch change → `resync_all`) is done. There must be at least one peer.
- **Counters and CDTs** lose more the longer the outage. See section 6.

### 5.2 Effect of the WAN link improvements, and an ocean crossing (2026-12-07, 30 s of load, 100 B values)

Protocol v2 (plaintext, 1 connection, whole records) compared with v3 (TLS 1.3 with certificates, zstd, 2 streams, delta, pipeline of 64) on the same host with the same scenarios.

| Scenario | Metric | v2 (run at 14:20) | v3 |
|---|---|---|---|
| oneway (no delay, maximum rate) | peak shipping rate | 171,000 rec/s | **368,000 rec/s** |
| | lag p50 / p99 | 3,192 / 3,639 ms | **47 / 824 ms** |
| | drain after the load | 1.84 s | **0.81 s** |
| wan (RTT 50 ms, maximum rate) | peak shipping rate | 52,000 rec/s | **133,000 rec/s** |
| | lag p50 / p99 | 12,905 / 14,053 ms | **4,811 / 5,905 ms** |
| | drain | 7.11 s | **2.26 s** |
| Bytes on the wire (per record, without TLS records) | | not measured | **24.8 B** (157 B before compression, zstd 6.3×) |

The **ocean** scenario (`--scenarios ocean`) imitates an ocean-crossing link: RTT 250 ms, 0.5% packet loss and a cap of 200 Mbit/s in each direction (tc netem), while both DCs write 5,000 records per second each to the same key space.

| Result | Value |
|---|---|
| Convergence | equal (189,685 records), drain after the load 0.97 s |
| lag DC1→DC2 p50 / p99 / max | 750 / 1,451 / 1,629 ms |
| lag DC2→DC1 p50 / p99 / max | 993 / 2,147 / 2,402 ms |
| Bytes on the wire per record | 23.6 B (zstd 6.8×) |

The lag contains the RTT of 250 ms and the fixed delays of the pipeline, such as `lst-margin-ms` and the pull interval. To ship more writes across an ocean use `peer-streams`, `max-inflight-batches` and BBR from section 3.3.

## 6. Known limits / next steps

- **Concurrent operations on counters and CDTs** are LWW: one side's result survives. Example: of two concurrent `increment`s at the two sides, one is lost. CRDT counters are not implemented.
- **A record deleted by a UDF** leaves only bin-level tombstones, no floor. An old write to another bin that arrives after the UDF delete can therefore survive.
- **Batch deletes and internal deletes** are FORBIDDEN in an XDR namespace. A client's single-record delete is supported.
- **Truncate and eviction are not replicated.** Eviction in an XDR namespace is refused at start.
- **What has been verified**: 2 DCs. Each DC was a single node or a cluster of 3, 6 or 10 nodes (always RF 2). Storage mixed the memory engine with the persistent configurations (DC1 of the single-node bed = `device` file, DC1 of the cluster bed = memory + file). The 6-node and 10-node beds passed the same whole suite (including faults, the 75-second partition and the chaos test) (section 4). 3 or more DCs (several peers) are supported by the code but not tested. Everything ran on docker beds on one host - a real WAN, real SSD devices and continuous operation over days have not been verified here (delay, loss and partitions are simulated with `tc netem` and iptables). The server patch has not been run in a sanitizer build (only the daemon: ASan, UBSan, LSan, TSan).
- **What has been verified of the lifted CE limits** (section 3.2): 10 + 10 nodes (the whole XDR suite); 9 nodes with 3 namespaces and 4 TiB of configured storage per node (1.6 times the stock CE limit); and a stock CE cluster of 8 replaced by this server one node at a time, then grown to 10. The storage went beyond the limit in **configured size** only, with sparse files - actually filling more than 5 TiB, clusters larger than 10 nodes and 4 or more namespaces have not been run. The upper bounds themselves (256, 32) are ranges the server code accepts by design, but how the CE-only code behaves at those sizes has been checked only as far as stated. Test at the same scale before going to a large cluster.
- **Persistent storage and deletes**: a cemetery is collected once the safe point has passed it. If the node cold-starts after that, an old copy still in the file can come back on that node - when the cemetery's block was reused first; the same property as a non-durable delete in stock CE. Such a record's LUT is usually older than the node's checkpoint, so it is not shipped to the other DC again (it stays in this DC only). A record written just before the node went down is caught by the recovery scan and shipped to the other DC again as well.
  - In a cluster the progress of a node that is down holds the safe point for `departed-safe-grace-ms` (default 60 s) and so keeps the cemeteries. If maintenance of a persistent node takes longer, raise this value, or bring a node that was down for long back empty (`cold-start-empty true` → migrations fill it).
- **Delta and re-created records**: when a record disappears at the other DC by expiry or truncate and is created again by a write there, a delta from here (changed bins only) is applied to that new record as it is, and the old bins do not follow (the same property as EE's `only-changed`). When the record does not exist at all, need-full sends all of it again. For namespaces where this pattern is common, set `delta-ship false`.
- **More than 1,000 writes per second on one record**: the LUT is in ms and grows by at least 1 with every write (HLC), so the stamps of such a record run ahead of the clock. A key that is hot at one DC only is no problem. For a key that is hot at both DCs at once, a local write is refused with FORBIDDEN when the other side's stamp is more than 60 seconds ahead (see "Clocks" below). A stamp more than 7 days ahead is refused by the receiver (`peer_rejected_total`).
- **Statistics**: a namespace's `objects` does not include cemeteries (they are in `tombstones`). The per-set `objects` still includes them, and a set truncate does not touch cemeteries (the tomb raider collects them).
- **Turning XDR off**: when `conflict-resolve-writes` is turned off on the patched server and it is restarted, the namespace behaves like stock CE. The cemeteries left in the file are dropped at the end of the cold start (until then they only serve to hide old copies). When it is turned on again, the records written while it was off go to the other DC too (checked by `tests/upgrade/storage.sh xdr-off`).
- **Going back to stock CE**: the stock CE binary cannot read the records (bin metadata, cemeteries) in a device/file used by an XDR namespace. The patched server therefore leaves a mark in the device header of an XDR namespace, and stock CE **refuses to start** on that device with `device has 'single-bin' data but 'single-bin' is no longer supported` (checked by `storage.sh stock`). Without the mark, stock CE would skip the records it cannot read, start, and serve the old copies and deleted records left in the file as if they were good data.
  - The easiest way back is to keep the patched server and only turn XDR off (previous item).
  - To change the binary to stock as well, move the data along the client path: asbackup → empty the device → start stock CE → asrestore. This path has not been tested here. Nodes holding XDR records and stock nodes cannot be mixed in one cluster (stock cannot read the records that come over by migration either).
  - The other direction (patched server + XDR on a file that stock CE used) just works. All the records are kept and go to the other DC in the first sync (checked by `storage.sh adopt`).
- **Split brain inside a cluster**: if the nodes of the minority side cannot read the epoch record and create a new one, the other DC resends everything once after the sides have merged (the data is safe because of LWW; it only costs bandwidth).
- **Memory**: the daemon keeps a zstd context per stream (about 9 MB per sending stream, about 8 MB per receiving connection) and an ack cache for delta of about 10 MB per peer. Large `peer-streams` and many remote nodes add up accordingly.
  - Receiving large records in a burst grows it for a moment by the batches in process, then it comes back. Once a large buffer has been freed, glibc raises its mmap and trim thresholds to that size (up to 32 / 64 MiB) and the per-thread arenas keep holding that much; the daemon pins both thresholds to 128 KiB at start and calls `malloc_trim` every 60 seconds.
  - Server: `storage-engine device` keeps recently written blocks in the post-write cache (default 256 MiB), so with continuing writes the heap grows up to that bound. Stock CE behaviour, unrelated to the XDR patch.
  - Server: with connections being made and closed over and over, the heap (`heap_allocated_kbytes`) grows a little for a while, then stops. The allocator caches of the service threads fill up (5 per CPU with a device namespace); this is stock CE behaviour as well. Stock CE 8.1.2.5 without XDR, given the same writes and deletes, is flat for all 24 cycles on one connection (1,230 MB) and grows by 58 MB over 24 cycles, slowing down (+1 MB in the last 8 cycles), when the connection is changed every 200 operations. In the memory check of the XDR beds (section 4) the device engine server stopped at about 15 cycles (+12 MB) and the memory engine server at about 6 cycles (+1 MB).
- **Strong Consistency mode** is out of scope (AP namespaces are assumed).
- **The ring (default 4M entries, in memory)**: an overflow or a restart is covered by a SCAN from the LST.
  - A SCAN response is capped at 200,000 records per partition. A larger partition is scanned on from the last digest, so there is no limit on the size of a partition.
  - SCAN filters by the record LUT, so it walks the whole index of the namespace. At hundreds of millions of records the cost of a catch-up scan needs to be verified separately.
  - A SCAN request runs on a service thread of the server. One response is cut at 400,000 digests and the daemon asks again for the remaining partitions, but with very large partitions lower `scan-pids-per-request` to shorten the time one request holds a thread.
- **WAN throughput ceiling**: it cannot exceed the window (`peer-streams × max-inflight-batches × batch-records`) ÷ RTT. Across an ocean use the values recommended in section 3.3.
- **What delta assumes**: every DC ships the bins of its own origin directly to every other DC (full mesh). Relaying, as in A→B→C, is not supported.
- **Revoking keys and certificates**: replace a leaked key by the rotation procedure above. With certificates, CRL/OCSP are not checked (change the CA).
- **Clocks**: a large clock difference between the DCs blurs the meaning of "latest" by that much.
  - A local write is refused when a bin stamp **set by another DC** is more than 60 seconds ahead of the current time (the skew bound). Stamps set by the node's own DC are not checked (an HLC running ahead on a hot key is normal).
  - A write that arrives by XDR is refused when its stamp is more than 7 days ahead of the receiver's clock (this keeps a broken clock from making a record "latest" forever).
  - NTP synchronization is assumed.

## 7. Monitoring (Prometheus)

Every daemon serves the Prometheus text format at `http://<node>:9146/metrics` (`metrics-listen`). Every series carries the labels `dc`, `namespace` and `node` (node-id); series per remote DC carry `peer` as well. These files come with it:

| File | Contents |
|---|---|
| `monitoring/prometheus.yml` | Sample scrape configuration. List every node of every DC as a target (6 nodes × 2 DCs = 12 targets). |
| `monitoring/alerts.yml` | 15 alert rules, checked with `promtool check rules`. |
| `monitoring/grafana-dashboard.json` | Grafana dashboard (16 panels, a DC variable). Import it in Grafana. |
| `docker-compose.cluster.yml` `--profile monitoring` | Prometheus for the cluster bed. No host port is published. Scraping and rule evaluation are checked by tests. |

**Main metrics** (prefix `aerospike_ce_xdr_`):

| Metric | Type | Meaning |
|---|---|---|
| `peer_connected{peer}` | gauge | Whether the remote DC is connected |
| `peer_lag_seconds{peer}` | gauge | This node's shipping lag (now − published LST) |
| `peer_cluster_lag_seconds{peer}` | gauge | The lag of the slowest node of this cluster |
| `peer_inbound_lag_seconds{peer}` | gauge | The remote cluster's lag in shipping to us (as told by the remote) |
| `peer_nodes_reporting{peer}` / `cluster_size` | gauge | Nodes that record progress / nodes in the cluster. If they differ, some node has no daemon. |
| `master_partitions` | gauge | Partitions this node is master of (= ships). They sum to 4096 over a DC. |
| `peer_handoff_pending_partitions{peer}` | gauge | Partitions taken over and not shipped yet |
| `safe_lut_lag_seconds` | gauge | Age of the safe point. Tombstones younger than this are kept. |
| `tombstones`, `tombstones_raided_total` | gauge / counter | Tombstones on this node, tombstones collected |
| `peer_records_shipped_total`, `peer_bins_shipped_total`, `peer_batches_total` | counter | Shipped volume |
| `inbound_records_total{result=applied\|lost_conflict\|rejected\|retry\|abandoned}` | counter | Result of receiving. `lost_conflict` means the local record was newer and is normal. `abandoned` is a record dropped without being applied because the connection broke (the sender ships it again). |
| `peer_recoveries_total{kind=lst\|handoff}`, `peer_scan_catchups_total`, `peer_ring_gaps_total` | counter | How often the recovery paths ran |
| `peer_errors_total`, `peer_rejected_total` | counter | Link / send failures, records the remote refused for good |
| `peer_read_errors_total` | counter | Records not shipped because the local node could not read them (storage error). Must be 0. The digests are in the daemon log |
| `peer_ring_backlog{peer}`, `ring_overwritten_total` | gauge / counter | Backlog in the ring, entries overwritten |
| `peer_full_resync{peer}`, `paused`, `up`, `uptime_seconds`, `build_info{version}` | gauge | State, daemon version (`aerospike-ce-xdr --version`, `version` in `--stats`) |
| `peer_bytes_total{peer,dir=out\|in,kind=wire\|raw}`, `peer_compression_ratio{peer}` | counter / gauge | Link bytes (wire = actually sent, raw = before compression), compression ratio |
| `peer_delta_records_total`, `peer_need_full_total` | counter | Records sent as delta, records sent again in full because the remote did not have them |
| `peer_streams`, `peer_link_tls`, `peer_link_compressed`, `tls_enabled` | gauge | Connected streams, whether the link has TLS / compression |
| `apply_route_total{route=direct\|local}`, `apply_direct_fallbacks_total`, `router_mapped_partitions` | counter / gauge | Received records written directly on the master and sent to the local node; partitions whose master is known (must be 4096) |
| `inbound_rejected_total{reason=peer_allow\|tls\|hello\|limit}`, `inbound_need_full_total`, `inbound_bytes_total{kind}` | counter | Connections refused (`limit` = above `max-connections`), records answered with need-full, bytes received |
| `inbound_max_idle_seconds` | gauge | The longest silence among the incoming peer connections. Heartbeats go to every stream, so it should be near `heartbeat-ms` |
| `inbound_connections`, `inbound_batches_total`, `apply_queue_batches` | gauge / counter / gauge | Incoming peer connections, batches applied, batches waiting in the apply pool |
| `peer_connects_total`, `peer_recovering{peer}`, `peer_handoff_skips_total` | counter / gauge / counter | Successful connects, 1 during a recovery or handoff scan, changes left to the partition's new master |
| `ring_writes_total`, `partitions_gained_total`, `cluster_changes_total`, `src_id` | counter / gauge | Changes recorded in this node's ring, partitions taken over, changes of the cluster key, this DC's src-id |

**Alert rules** (`alerts.yml`):

| Alert | Condition |
|---|---|
| `CeXdrDaemonDown` | scrape fails for 1 minute |
| `CeXdrPeerDisconnected` | the remote is disconnected for 1 minute |
| `CeXdrLagHigh` | lag above 60 seconds for 2 minutes |
| `CeXdrLagCritical` | lag above 15 minutes for 5 minutes |
| `CeXdrNodeNotReporting` | nodes recording progress < cluster size, for 5 minutes |
| `CeXdrSafePointStuck` | the safe point stands still for 1 hour, for 10 minutes |
| `CeXdrHandoffStuck` | partitions taken over are not shipped, for 10 minutes |
| `CeXdrPeerLinkInsecure` | the link is without TLS for 10 minutes |
| `CeXdrConnectionsRejected` | more than 5 peer connections refused in 10 minutes (misconfiguration or probing) |
| `CeXdrRecordsRejected` | the remote refuses records |
| `CeXdrReadErrors` | there are records the local node could not read and so did not ship |
| `CeXdrShipErrors` | sends keep failing |
| `CeXdrInboundRetries` | applying received records keeps being retried |
| `CeXdrFullResync` | resending everything after the remote cluster lost its data |
| `CeXdrPaused` | paused by an administrator for 10 minutes |

The server's own metrics (memory, stop-writes, namespace statistics) are collected with the official **aerospike-prometheus-exporter** (works with CE, default port 9145). During a long outage watch `tombstones` together with the server's memory usage (section 5.1).

## 8. Packages and releases

The server (with the patch) and the daemon are built as install packages per distro. **There is one version only**: the version of the CE server underneath is the release version.

| File | Contents |
|---|---|
| `VERSION` | The pinned CE version = the release version = the version of the packages and the daemon (now `8.1.2.5-4`, tag `v8.1.2.5-4`). A re-release that changes only XDR on the same server version gets a package revision, as in `8.1.2.5-4` (none means 1). |
| `packaging/server.commit` | The upstream commit that version is built from (`36bd2daa`, "Publish CE v8.1.2.5 to master") |

- **Checking for a newer CE.** `packaging/update_server.sh` finds the latest published CE from the "Publish CE vX to master" commits on upstream `master`. With `--apply` it pins `VERSION` and `server.commit` to that version. Then port `patches/ce-xdr.patch` to the new version and get `./verify.sh full` to pass (section 2.1: the patch applying to a clean source, the suites on the beds, sanitizers, the chaos test, rolling upgrade from the previous release, adopting a stock CE file, performance and packages, all in one run).
- **Why not 8.2.0.0.** Upstream has a tag `v8.2.0.0`, but the jemalloc submodule commit of that tag is not in the public repository, so it cannot be built. The bare tag `8.2.0.0` merely marks the next release and points at the 8.1.2.5 commit. The latest published CE is therefore 8.1.2.5 (checked 2026-12-07).

| Package | Contents | Version (deb / rpm) |
|---|---|---|
| `aerospike-ce-xdr-server` | The patched `asd` with the same file layout as upstream (`aerospike.service`, `/etc/aerospike/aerospike.conf`, `/opt/aerospike/...`, creates the user `aerospike`). Adds the sample `/etc/aerospike/sample/aerospike_ce_xdr.conf` and `/opt/aerospike/doc/ce-xdr.patch`. Replaces `aerospike-server-community` (Provides/Conflicts/Replaces) | `8.1.2.5-4` / `8.1.2.5-4.el9` |
| `aerospike-ce-xdr` | `/usr/bin/aerospike-ce-xdr`, `aerospike-ce-xdr.service` (DynamicUser, not enabled automatically), conffile `/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf` (refuses to start until the 3 required lines are filled in), `/usr/share/doc/aerospike-ce-xdr/monitoring/` | `8.1.2.5-4` / `8.1.2.5-4.el9` |

- `asd --version` and `asinfo -v build` return `8.1.2.5`, exactly like upstream (tool compatibility; the build SHA is the upstream commit).
- `aerospike-ce-xdr --version` and the metric `build_info{version}` show the package version `8.1.2.5-4`.
- The package name differs, so an `apt upgrade` / `dnf upgrade` from the stock repository cannot silently overwrite the patched server.
- A namespace without XDR (no `conflict-resolve-writes`) behaves exactly like stock CE.
- Build telemetry (`AEROSPIKE_TELEMETRY`) is off.

```bash
packaging/build_packages.sh                 # ubuntu24.04 (default)
packaging/build_packages.sh all             # ubuntu22.04 ubuntu24.04 debian12 el9
packaging/smoke_test.sh all                 # install into a clean container → check versions → start asd (XDR namespace) + daemon → check /metrics
# result: dist/8.1.2.5-4/aerospike-ce-xdr-server-8.1.2.5-4-ubuntu24.04-amd64.deb,
#         dist/8.1.2.5-4/aerospike-ce-xdr-8.1.2.5-4-ubuntu24.04-amd64.deb, ..., SHA256SUMS
```

- The server is always built from a clean checkout of the pinned commit (`temps/pkg-src/`, made once) with `patches/ce-xdr.patch` applied. The development tree `temps/aerospike-server` is not used.
- The build runs inside a container of each distro, so the dependencies (`Depends`/`Requires`) are computed for that distro.

**Releasing.** First get `./verify.sh full` to pass (section 2.1). `.github/workflows/ci.yml` runs `./verify.sh quick` on every push and PR; the other levels can be started by hand from the Actions page. Pushing a tag `v<VERSION>` runs `.github/workflows/release.yml`: it builds the 4 distros, runs the smoke test and uploads the packages, `SHA256SUMS` and the install notes (`packaging/release_notes.sh`) to a GitHub Release. It fails when the tag differs from `VERSION`. Started by hand from the Actions page it only makes artifacts, no Release.

```bash
git tag v8.1.2.5 && git push origin master v8.1.2.5
# a re-release with XDR changes only: echo 8.1.2.5-4 > VERSION; git commit -am "8.1.2.5-4"; git tag v8.1.2.5-4; git push origin master v8.1.2.5-4
```

**Installing (every node of both DCs).**

```bash
sudo apt install ./aerospike-ce-xdr-server-8.1.2.5-4-ubuntu24.04-amd64.deb ./aerospike-ce-xdr-8.1.2.5-4-ubuntu24.04-amd64.deb
# el9: sudo dnf install ./aerospike-ce-xdr-server-8.1.2.5-4-el9.x86_64.rpm ./aerospike-ce-xdr-8.1.2.5-4-el9.x86_64.rpm
```

1. `/etc/aerospike/aerospike.conf`: add `xdr { src-id N }` (the same within a DC, different per DC) and `conflict-resolve-writes true` in the namespace to replicate, then `systemctl restart aerospike`. Server environment variables such as the ring size go into `/etc/sysconfig/aerospike`.
2. `/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf`: `dc-name`, `namespace`, `peer <remote DC> host:3100,...`, and the link key `peer-key <remote DC> <key file>` (section 3.3; without a key or certificates the link is plaintext).
3. `systemctl enable --now aerospike-ce-xdr`. Open TCP 3100 between the DCs and let an external Prometheus scrape (pull) :9146/metrics of every node (section 7).

Installed on a stock CE 8.1.2.5 node, the deb replaces it in place (`aerospike-server-community` is removed; data and conffiles are kept). On el9 use `dnf swap aerospike-server-community ./aerospike-ce-xdr-server-...rpm`. The data files stock CE used are taken over as they are. The other way round, stock CE cannot open a file an XDR namespace used (section 6, "Going back to stock CE").

**Checking the configuration.** After changing the daemon's configuration, check it before restarting. It reads the syntax, the ranges of the values and even the key and certificate files; on a problem it prints the reason and ends with exit code 2.

```bash
aerospike-ce-xdr --check-config /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf
# /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf: ok (dc-name dc1, namespace test, 1 peer, link pre-shared key)
```

**Upgrading (an earlier release → this release).** One node at a time, while taking writes. The configuration files are kept.

```bash
systemctl stop aerospike-ce-xdr                                   # 1) stop the daemon
apt install ./aerospike-ce-xdr-server-*.deb ./aerospike-ce-xdr-*.deb   # 2) install both packages
systemctl restart aerospike && systemctl start aerospike-ce-xdr   # 3) start the server and the daemon
asinfo -v 'cluster-stable:size=<number of nodes>;ignore-migrations=false'  # 4) wait until every node answers the same cluster key, then the next node
```

- **Skipping 4) loses data.** A memory engine node comes back empty and migrations fill it again. With RF 2, taking the next node down before that leaves partitions with both copies gone, and records the other DC has already shipped do not come again (the same rule as a rolling restart of stock Aerospike). While the answer is `ERROR:...:unstable cluster`, wait.
- `tests/upgrade/upgrade.sh` runs this procedure with write load at both DCs and checks at every step with the oracle (section 2.1) that nothing is lost, reverted or resurrected.

| From | Procedure | The link between the DCs while versions are mixed |
|---|---|---|
| `8.1.2.5-3` | Rolling; one DC at a time is fine. Only the server's limits change, and nodes of the two releases form one cluster. **Go beyond 8 nodes, 2 namespaces or the storage limit only after every node of the cluster is upgraded** (section 3.2) | **Replicates** (same daemon, same protocol) |
| `8.1.2.5-2` | Rolling; one DC at a time is fine | **Replicates** (protocol v3 as before; checked in both directions) |
| `8.1.2.5` | Rolling within a DC. Upgrade the two DCs shortly after each other | **Does not replicate** (protocol v2 ↔ v3, no link security). Nothing is lost - both sides hold their changes and catch up once both DCs are upgraded (checked with the oracle). Lag alerts fire meanwhile. The admin port moving to `admin-listen` (127.0.0.1:3101) is part of this step |

A restart of a node with persistent storage is a cold start, so set `departed-safe-grace-ms` longer than a restart takes (section 6, "Persistent storage and deletes").

### History

The details are in [CHANGELOG.md](CHANGELOG.md) (the release notes include the version's section).

| Version | Changes |
|---|---|
| `8.1.2.5-4` | **No CE limits**: cluster nodes 8 → 256, namespaces 2 → 32, no limit on a node's storage (was 5 TiB ÷ 8) (section 3.2). The daemon is the same as in 8.1.2.5-3. Verification gained the `limits` stage (9 nodes, 3 namespaces, 4 TiB per node, with a stock CE control) and the 10 + 10 node bed (`cluster10`). |
| `8.1.2.5-3` | Stabilization. **Persistent storage** (the XDR state restored at cold start); **a value going back when a persistent node returned with old copies - fixed** (an XDR namespace is pinned to `last-update-time`); shipping stalling on large records - fixed; read-touch replicates; heartbeats on every stream; unreadable records skipped and alerted; clean shutdown; a limit on connections before authentication (`max-connections`); daemon memory not coming back after receiving large records - fixed. Sanitizer, fuzzer and memory verification (section 4). **Stock CE starting on the data file of an XDR namespace and serving old data - fixed** (device mark → refuses to start). Verification harness added: `verify.sh` (chaos test + oracle, sanitizer suites, rolling upgrade, data file compatibility, 6-node bed), `--check-config`. |
| `8.1.2.5-2` | WAN link: TLS 1.3 pre-shared keys (certificates optional), protocol v3, delta shipping, zstd, several streams, direct apply on the partition master. Not released as packages. |
| `8.1.2.5` | First release: server patch (bin-level LWW, replicated deletes, change ring), daemon, clusters, Prometheus metrics, deb/rpm packages. |
