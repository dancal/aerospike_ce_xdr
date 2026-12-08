"""Random workload + random faults + an oracle (test_zzz_chaos.py, the upgrade
and rollback scenarios).

Workload: writer threads at both DCs put / delete bins / remove / replace
records of two kinds:

  * own keys - written at one DC only. The writer knows exactly what the
    record holds after every acknowledged operation; in the end BOTH DCs must
    hold exactly that (nothing lost, nothing reverted, nothing resurrected).
  * shared keys - written at both DCs at once. Both DCs must end with the same
    record, and every bin must hold the last thing one of the two DCs did to
    it (bin-level last-writer-wins never invents or digs up a value).

An operation the server did not answer (node down, timeout) is repeated until
it is answered - every operation is idempotent - after a pause longer than the
client's timeout, so that the first attempt cannot land after the repeat.

Faults (class Faults) are whatever the bed supports: daemons paused, killed
and restarted, the link between the DCs cut or degraded, a node (cluster bed)
or the file-backed server (single-node bed) stopped and started.

Everything derives from one seed, printed on failure.
"""

import collections
import itertools
import random
import threading
import time

import aerospike
from aerospike import exception as ex

from conftest import (ALL_DAEMONS, CLUSTER_NODES, DC1, DC2, NS, PREFIX,
                      daemon_hosts, daemon_pause, daemon_stats, wait_until)
from netfault import NetFault

BINS = ["b0", "b1", "b2", "b3", "b4", "b5"]
ABSENT = None
WRITE = {"total_timeout": 1000, "max_retries": 0}
READ = {"total_timeout": 3000}
IN_DOUBT_WAIT = 1.5      # > WRITE["total_timeout"]
GIVE_UP = 300            # an operation nobody answers for this long fails the run
N_PARTITIONS = 4096


def seeds(dc):
    """Every node of a DC as a client seed - any one of them may be down."""
    return [(h, 3000) for h in daemon_hosts(dc)]


def connect_dc(dc, retries=60):
    last = None
    for _ in range(retries):
        try:
            return aerospike.client({"hosts": seeds(dc),
                                     "policies": {"timeout": 5000}}).connect()
        except Exception as e:  # noqa: BLE001 - a node on its way up
            last = e
            time.sleep(1)
    raise last


def short(v):
    r = repr(v)
    return r if len(r) <= 48 else r[:45] + "..."


class Workload:
    def __init__(self, clients, set_name, seed, own_keys=300, shared_keys=200,
                 threads=2, rate=120, big_values=True):
        self.clients = clients                    # {"dc1": client, "dc2": client}
        self.set = set_name
        self.seed = seed
        self.threads_per_dc = threads
        self.rate = rate                          # operations a second, per thread
        self.big_values = big_values
        self.own_names = {dc: [f"{dc}-{i}" for i in range(own_keys)] for dc in clients}
        self.shared_names = [f"s-{i}" for i in range(shared_keys)]
        # own keys: name -> {bin: value}; a record that does not exist has no entry
        self.own = {dc: {} for dc in clients}
        # shared keys: name -> {bin: [values this DC may have left last]}
        self.opinion = {dc: {} for dc in clients}
        self.history = collections.defaultdict(lambda: collections.deque(maxlen=10))
        self.counts = collections.Counter()
        self.failed = []                          # operations that never got an answer
        self._stop = threading.Event()
        self._threads = []
        self._t0 = time.time()

    # -- the oracle outlives the process (upgrade / rollback scenarios) ----------

    def state(self):
        return {"set": self.set, "seed": self.seed, "own_names": self.own_names,
                "shared_names": self.shared_names, "own": self.own, "opinion": self.opinion,
                "history": {k: list(v) for k, v in self.history.items()},
                "counts": dict(self.counts)}

    @classmethod
    def from_state(cls, clients, st):
        wl = cls(clients, st["set"], st["seed"], own_keys=0, shared_keys=0)
        wl.own_names, wl.shared_names = st["own_names"], st["shared_names"]
        wl.own, wl.opinion = st["own"], st["opinion"]
        for k, v in st["history"].items():
            wl.history[k].extend(v)
        wl.counts.update(st["counts"])
        return wl

    # -- running ---------------------------------------------------------------

    def start(self):
        for d, dc in enumerate(sorted(self.clients)):
            for t in range(self.threads_per_dc):
                th = threading.Thread(target=self._run, args=(dc, d, t), daemon=True,
                                      name=f"wl-{dc}-{t}")
                th.start()
                self._threads.append(th)
        return self

    def stop(self, timeout=GIVE_UP + 30):
        """Every thread finishes the operation it is in (repeating it until
        the server answers - heal the bed first)."""
        self._stop.set()
        deadline = time.time() + timeout
        for th in self._threads:
            th.join(max(0.1, deadline - time.time()))
        alive = [th.name for th in self._threads if th.is_alive()]
        assert not alive, f"workload threads still waiting for an answer: {alive}"
        assert not self.failed, f"operations never answered: {self.failed[:5]}"

    def ops(self):
        return sum(v for k, v in self.counts.items() if not k.startswith("_"))

    def _run(self, dc, d, t):
        rnd = random.Random(self.seed * 1000 + d * 100 + t)
        client = self.clients[dc]
        own = [n for i, n in enumerate(self.own_names[dc]) if i % self.threads_per_dc == t]
        shared = [n for i, n in enumerate(self.shared_names) if i % self.threads_per_dc == t]
        seq = itertools.count(1)
        period = 1.0 / self.rate
        nxt = time.time()

        while not self._stop.is_set():
            is_shared = bool(shared) and (not own or rnd.random() < 0.4)
            name = rnd.choice(shared if is_shared else own)
            kind, bins = self._pick(rnd, f"{dc}.{t}.{next(seq)}")
            try:
                self._apply(dc, client, name, is_shared, kind, bins)
            except Exception as e:  # noqa: BLE001
                self.failed.append((dc, name, kind, repr(e)))
                return
            nxt += period
            delay = nxt - time.time()
            if delay > 0:
                time.sleep(delay)
            else:
                nxt = time.time()

    def _value(self, rnd, tag):
        k = rnd.randrange(16)
        n = rnd.getrandbits(40)
        if k < 5:
            return n
        if k < 9:
            return f"{tag}:" + "x" * rnd.randrange(0, 200)
        if k < 11:
            return [tag, n, 1.5]
        if k < 13:
            return {"t": tag, "n": n}
        if k < 15:
            return bytearray(tag.encode() + bytes(rnd.randrange(0, 64)))
        if self.big_values and rnd.randrange(25) == 0:   # ~1 in 400: 50-300 KB
            return f"{tag}:" + "y" * rnd.randrange(50_000, 300_000)
        return float(n) / 7

    def _pick(self, rnd, tag):
        r = rnd.random()
        if r < 0.55:
            return "put", {b: self._value(rnd, tag) for b in rnd.sample(BINS, rnd.randint(1, 3))}
        if r < 0.70:
            return "delbin", {rnd.choice(BINS): ABSENT}
        if r < 0.85:
            return "remove", {}
        return "replace", {b: self._value(rnd, tag) for b in rnd.sample(BINS, rnd.randint(1, 3))}

    def _apply(self, dc, client, name, is_shared, kind, bins):
        key = (NS, self.set, name)
        if kind == "put":
            call = lambda: client.put(key, bins, policy=WRITE)                    # noqa: E731
        elif kind == "delbin":
            call = lambda: client.put(key, {b: aerospike.null() for b in bins},   # noqa: E731
                                      policy=WRITE)
        elif kind == "remove":
            call = lambda: client.remove(key, policy=WRITE)                       # noqa: E731
        else:
            call = lambda: client.put(key, bins, policy=dict(                     # noqa: E731
                WRITE, exists=aerospike.POLICY_EXISTS_CREATE_OR_REPLACE))

        # Until the server answers: done (True) or "nothing there" (False).
        first = time.time()
        attempts = 0
        while True:
            attempts += 1
            try:
                call()
                done = True
                break
            except (ex.RecordNotFound, ex.BinNotFound):
                done = False
                break
            except ex.ParamError:
                raise
            except ex.AerospikeError:
                self.counts["_retries"] += 1
                if time.time() - first > GIVE_UP:
                    raise
                time.sleep(IN_DOUBT_WAIT)
        in_doubt = attempts > 1
        self.counts[kind] += 1
        self.history[name].append((round(time.time() - self._t0, 3), dc, kind,
                                   {b: short(v) for b, v in bins.items()},
                                   "done" if done else "absent", attempts))

        if not is_shared:
            # The one writer of this key: whatever the answer, the record now
            # holds what the operation leaves behind.
            m = self.own[dc]
            if kind == "put":
                m.setdefault(name, {}).update(bins)
            elif kind == "delbin":
                rec = m.get(name)
                if rec is not None:
                    for b in bins:
                        rec.pop(b, None)
                    if not rec:
                        del m[name]
            elif kind == "remove":
                m.pop(name, None)
            else:
                m[name] = dict(bins)
            return

        # Shared key: what this DC may have left in each bin. "Nothing there"
        # without a lost answer means this DC did nothing; after a lost answer
        # the first attempt may have done it.
        op = self.opinion[dc].setdefault(name, {})
        if kind == "put":
            touched = dict(bins)
        elif kind == "delbin":
            touched = {b: ABSENT for b in bins}
        elif kind == "remove":
            touched = {b: ABSENT for b in BINS}
        else:
            touched = {b: bins.get(b, ABSENT) for b in BINS}
        for b, v in touched.items():
            if done:
                op[b] = [v]
            elif in_doubt:
                op[b] = op.get(b, [ABSENT]) + [v]

    # -- the oracle ------------------------------------------------------------

    @staticmethod
    def _read(client, key):
        deadline = time.time() + 30
        while True:
            try:
                return client.get(key, policy=READ)[2]
            except ex.RecordNotFound:
                return None
            except ex.AerospikeError:
                if time.time() > deadline:
                    raise
                time.sleep(0.3)

    def check(self, readers=None):
        """Violations of the oracle right now ([] - both DCs are as they must be)."""
        readers = readers or self.clients
        bad = []
        for dc in self.own_names:
            for name in self.own_names[dc]:
                want = self.own[dc].get(name)
                for side, c in readers.items():
                    got = self._read(c, (NS, self.set, name))
                    if got != want:
                        bad.append((name, f"own key of {dc} at {side}: "
                                          f"has {short(got)}, written {short(want)}"))
        for name in self.shared_names:
            got = {side: self._read(c, (NS, self.set, name)) for side, c in readers.items()}
            sides = sorted(got)
            if any(got[s] != got[sides[0]] for s in sides):
                bad.append((name, "shared key differs: " +
                            ", ".join(f"{s} {short(got[s])}" for s in sides)))
                continue
            rec = got[sides[0]] or {}
            for b in BINS:
                allowed = []
                for dc in self.opinion:
                    allowed += self.opinion[dc].get(name, {}).get(b, [])
                if not allowed:
                    allowed = [ABSENT]
                v = rec.get(b, ABSENT)
                if not any(v == a for a in allowed):
                    bad.append((name, f"shared key bin {b}: has {short(v)}, the DCs last "
                                      f"wrote {[short(a) for a in allowed]}"))
        return bad

    def report(self, bad, limit=12):
        lines = [f"{len(bad)} oracle violations (seed {self.seed}, set {self.set}, "
                 f"{self.ops()} operations, {self.counts['_retries']} repeated):"]
        for name, what in bad[:limit]:
            lines.append(f"  {name}: {what}")
            for h in self.history[name]:
                lines.append(f"      t+{h[0]:<8} {h[1]} {h[2]:<7} {h[4]:<6} x{h[5]} {h[3]}")
        return "\n".join(lines)

    def converge(self, timeout=180, readers=None):
        """Wait until the oracle holds, then make sure it still does a little
        later (a late stale write would show up then)."""
        deadline = time.time() + timeout
        bad = self.check(readers)
        while bad and time.time() < deadline:
            time.sleep(1)
            bad = self.check(readers)
        assert not bad, self.report(bad)
        time.sleep(3)
        bad = self.check(readers)
        assert not bad, "changed after converging - " + self.report(bad)


# ------------------------------------------------------------------------------
# The bed.
#

def _cluster_key(client, size):
    keys = []
    try:
        for _, (err, resp) in client.info_all(
                f"cluster-stable:size={size};ignore-migrations=false").items():
            if err is not None or not resp:
                return None
            keys.append(resp.strip().split("\t")[-1])
    except aerospike.exception.AerospikeError:
        return None
    if len(keys) != size or len(set(keys)) != 1 or "ERROR" in keys[0].upper():
        return None
    return keys[0]


def cluster_stable(client, size):
    """The DC's cluster is whole and has nothing left to migrate - the server's
    own check (cluster-stable, what a rolling restart waits on), the same
    cluster key from every node, twice in a row. Stopping the next node of a
    replication-factor-2 cluster before this holds loses the partitions the
    last one has not been given back yet."""
    first = _cluster_key(client, size)
    if first is None:
        return False
    time.sleep(0.2)
    return _cluster_key(client, size) == first


def bed_ready(clients=None):
    """Every daemon connected and idle; on the cluster bed both clusters
    complete with every partition mastered and nothing left to migrate."""
    for dc in ("dc1", "dc2"):
        sts = [daemon_stats(h) for h in daemon_hosts(dc)]
        for s in sts:
            if s["paused"]:
                return False
            for p in s["peers"]:
                if not p["connected"] or p["recovering"] or p["gain_pending"]:
                    return False
                if CLUSTER_NODES and p["nodes_reporting"] != CLUSTER_NODES:
                    return False
            if CLUSTER_NODES and s["cluster_size"] != CLUSTER_NODES:
                return False
        if sum(s["masters"] for s in sts) != N_PARTITIONS:
            return False
        if clients and not cluster_stable(clients[dc], CLUSTER_NODES or 1):
            return False
    return True


def wait_bed_ready(clients=None, timeout=240):
    wait_until(lambda: bed_ready(clients), timeout=timeout, interval=1,
               msg="every daemon connected and idle, clusters complete")


def servers_ready(clients):
    """Both clusters whole and done migrating - asked of the servers only
    (daemons of another version answer STATS differently, or elsewhere)."""
    return all(cluster_stable(c, CLUSTER_NODES or 1) for c in clients.values())


def wait_servers_ready(clients, timeout=240):
    wait_until(lambda: servers_ready(clients), timeout=timeout, interval=1,
               msg="both clusters whole, nothing left to migrate")


class Faults:
    """Faults the bed supports, one at a time: inject, hold, heal."""

    def __init__(self, docker_client, rnd, clients, log=print):
        self.d = docker_client
        self.rnd = rnd
        self.clients = clients
        self.log = log
        self.nf = NetFault(docker_client, prefix=PREFIX, nodes=CLUSTER_NODES)
        self.counts = collections.Counter()
        self.t0 = time.time()
        menu = [("pause", 3), ("daemon_kill", 2), ("daemon_restart", 2),
                ("wan_cut", 2), ("wan_slow", 1)]
        menu.append(("node_restart", 4) if CLUSTER_NODES else ("server_restart", 2))
        self.menu = [name for name, weight in menu for _ in range(weight)]

    # container names: <prefix>-<kind>-dc1 or <prefix>-<kind>-dc1-n2
    def _nodes(self):
        if CLUSTER_NODES:
            return [f"{dc}-n{i}" for dc in ("dc1", "dc2") for i in range(1, CLUSTER_NODES + 1)]
        return ["dc1", "dc2"]

    def _c(self, kind, node):
        return self.d.containers.get(f"{PREFIX}-{kind}-{node}")

    def _start(self, c):
        try:
            c.start()
        except Exception:  # noqa: BLE001 - restart policy got there first
            pass
        wait_until(lambda: (c.reload() or True) and c.status == "running", timeout=30,
                   msg=f"{c.name} running")

    def _healthy(self, c, timeout=90):
        wait_until(lambda: (c.reload() or True) and
                   c.attrs["State"].get("Health", {}).get("Status") == "healthy",
                   timeout=timeout, interval=0.5, msg=f"{c.name} healthy")

    def _hold(self, lo, hi):
        time.sleep(self.rnd.uniform(lo, hi))

    def run(self, seconds):
        deadline = time.time() + seconds
        while time.time() < deadline:
            name = self.rnd.choice(self.menu)
            t = time.time() - self.t0
            what = getattr(self, "f_" + name)()
            if what is None:
                self.counts["skipped"] += 1
            else:
                self.counts[name] += 1
                self.log(f"  t+{t:6.1f}s {name}: {what} ({time.time() - self.t0 - t:.1f} s)")
            self._hold(0.3, 2.5)

    # -- the faults ---------------------------------------------------------------

    def f_pause(self):
        hosts = self.rnd.sample(ALL_DAEMONS, self.rnd.randint(1, len(ALL_DAEMONS)))
        done = []
        try:
            for h in hosts:
                try:
                    daemon_pause(h, True)
                    done.append(h)
                except OSError:
                    pass
            self._hold(0.5, 4)
        finally:
            for h in done:
                self._unpause(h)
        return f"{len(done)} daemons paused"

    @staticmethod
    def _unpause(host):
        wait_until(lambda: daemon_pause(host, False) or True, timeout=60, interval=0.5,
                   msg=f"{host} resumed")

    def f_daemon_kill(self):
        node = self.rnd.choice(self._nodes())
        c = self._c("daemon", node)
        if c.status != "running":
            return None
        c.kill()
        self._hold(0.2, 3)
        self._start(c)
        return f"daemon {node} killed (SIGKILL) and started"

    def f_daemon_restart(self):
        node = self.rnd.choice(self._nodes())
        self._c("daemon", node).restart(timeout=10)
        return f"daemon {node} stopped (SIGTERM) and started"

    def f_wan_cut(self):
        self.nf.partition()
        try:
            self._hold(2, 10)
        finally:
            self.nf.heal()
        return "link between the DCs cut"

    def f_wan_slow(self):
        rtt, loss = self.rnd.choice([80, 200, 300]), self.rnd.choice([0, 0.5, 2])
        self.nf.set_rtt(rtt, loss_pct=loss)
        try:
            self._hold(4, 8)
        finally:
            self.nf.clear_rtt()
        return f"link at {rtt} ms RTT, {loss}% loss"

    def _dc_complete(self, dc):
        try:
            sts = [daemon_stats(h) for h in daemon_hosts(dc)]
            return all(s["cluster_size"] == CLUSTER_NODES for s in sts) and \
                sum(s["masters"] for s in sts) == N_PARTITIONS and \
                cluster_stable(self.clients[dc], CLUSTER_NODES)
        except Exception:  # noqa: BLE001
            return False

    def f_node_restart(self):
        # RF 2: one node of a DC at a time, and only once the last one is
        # back with its partitions - else stopping a node loses data, by design.
        dc = self.rnd.choice(("dc1", "dc2"))
        if not self._dc_complete(dc):
            return None
        n = self.rnd.randint(1, CLUSTER_NODES)
        node = f"{dc}-n{n}"
        srv, dmn = self._c("server", node), self._c("daemon", node)
        hard = self.rnd.random() < 0.5
        if hard:
            dmn.kill()
            srv.kill()
            # the daemon's restart policy must not bring it back into a dead namespace
            dmn.stop(timeout=1)
        else:
            dmn.stop(timeout=5)
            srv.stop(timeout=20)
        self._hold(1, 8)
        srv.start()
        self._healthy(srv)
        dmn.restart(timeout=5)   # into the server's new network namespace
        return f"node {node} {'killed' if hard else 'stopped'} and started"

    def f_server_restart(self):
        # The file-backed DC only: the in-memory one would lose what it had
        # not shipped yet (a single node - by design).
        srv, dmn = self._c("server", "dc1"), self._c("daemon", "dc1")
        srv.restart(timeout=30)
        self._healthy(srv)
        dmn.restart(timeout=10)
        return "server dc1 stopped and started (cold start from its file)"

    # -- the end -------------------------------------------------------------------

    def heal_all(self):
        for kind in ("server", "daemon"):
            for node in self._nodes():
                c = self._c(kind, node)
                if c.status != "running":
                    self._start(c)
                    if kind == "server":
                        self._healthy(c)
                        self._c("daemon", node).restart(timeout=5)
        self.nf.clear_all()
        for h in ALL_DAEMONS:
            self._unpause(h)


CRASH_MARKS = ("terminate called", "Segmentation fault", "SIGSEGV", "SIGABRT", "SIGBUS",
               "ERROR: AddressSanitizer", "ERROR: LeakSanitizer", "WARNING: ThreadSanitizer",
               "runtime error:", "stacktrace: frame", "*** stack smashing")


def crash_lines(docker_client, since):
    """Lines in the bed's container logs since `since` that only a crash or a
    sanitizer writes."""
    out = []
    names = [c.name for c in docker_client.containers.list(all=True)
             if c.name.startswith(f"{PREFIX}-server-") or c.name.startswith(f"{PREFIX}-daemon-")]
    for name in sorted(names):
        log = docker_client.containers.get(name).logs(since=int(since)).decode(errors="replace")
        for line in log.splitlines():
            if any(m in line for m in CRASH_MARKS):
                out.append(f"{name}: {line[:200]}")
    return out


def run_chaos(docker_client, set_name, seed, seconds, log=print, **workload_args):
    """One round: workload + faults for `seconds`, then heal, settle and hold
    the oracle. Returns the workload (counts, history)."""
    rnd = random.Random(seed)
    clients = {"dc1": connect_dc("dc1"), "dc2": connect_dc("dc2")}
    since = time.time()
    try:
        wait_bed_ready(clients)
        wl = Workload(clients, set_name, seed, **workload_args).start()
        faults = Faults(docker_client, rnd, clients, log)
        try:
            time.sleep(2)
            faults.run(seconds)
        finally:
            faults.heal_all()
            wl.stop()
        log(f"  {wl.ops()} operations ({dict(wl.counts)}), faults {dict(faults.counts)}")
        wait_bed_ready(clients)
        wl.converge()
        crashed = crash_lines(docker_client, since)
        assert not crashed, "crash / sanitizer output in the logs:\n" + "\n".join(crashed[:20])
        return wl
    finally:
        for c in clients.values():
            c.close()
