"""Multi-node clusters (docker-compose.cluster.yml, CLUSTER_NODES=3, RF 2):
one aerospike-ce-xdr per node. Each record is shipped once, by the daemon of
its master; a node failure hands its partitions - and whatever it had not
shipped yet - to the new masters; the safe point waits for every node.

Named zz_ so it runs last - it stops and restarts nodes.
"""

import json
import os
import random
import time
import urllib.parse
import urllib.request

import aerospike
import pytest

from chaos import cluster_stable
from conftest import (CLUSTER_NODES, NS, PREFIX, daemon_hosts, daemon_pause,
                      daemon_stats, dump_set, wait_until)

pytestmark = pytest.mark.skipif(CLUSTER_NODES == 0,
                                reason="needs the cluster bed (CLUSTER_NODES)")

N_PARTITIONS = 4096


def stats(dc):
    return [daemon_stats(h) for h in daemon_hosts(dc)]


def stats_alive(dc, dead):
    return [daemon_stats(h) for i, h in enumerate(daemon_hosts(dc), 1) if i != dead]


def cluster_ready(n=None):
    n = n or CLUSTER_NODES
    for dc in ("dc1", "dc2"):
        st = stats(dc)
        if sum(s["masters"] for s in st) != N_PARTITIONS:
            return False
        for s in st:
            p = s["peers"][0]
            if s["cluster_size"] != n or p["nodes_reporting"] != n:
                return False
            if not p["connected"] or p["recovering"] or p["gain_pending"]:
                return False
    return True


def wait_ready(timeout=120):
    wait_until(cluster_ready, timeout=timeout, interval=1,
               msg="both clusters complete, connected and idle")


def container(docker_client, kind, dc, n):
    return docker_client.containers.get(f"{PREFIX}-{kind}-{dc}-n{n}")


def stop_node(docker_client, dc, n):
    container(docker_client, "daemon", dc, n).stop(timeout=5)
    container(docker_client, "server", dc, n).stop(timeout=5)


def start_node(docker_client, dc, n):
    srv = container(docker_client, "server", dc, n)
    srv.start()
    wait_until(lambda: (srv.reload() or True) and
               srv.attrs["State"].get("Health", {}).get("Status") == "healthy",
               timeout=60, interval=1, msg=f"{dc}-n{n} healthy")
    # The sidecar shares the server's network namespace - restart it into
    # the new one.
    container(docker_client, "daemon", dc, n).restart(timeout=5)


def count(client, set_name):
    return len(dump_set(client, set_name))


def server_stat(client, name, context="statistics"):
    """A statistic summed over the nodes the client sees - None while one of
    them does not answer (a node on its way out or in). A name the servers
    do not have is an error (read as 0 it would pass every "== 0" wait)."""
    total, seen = 0, False
    try:
        for _, (err, resp) in client.info_all(context).items():
            if err is not None or not resp:
                return None
            for kv in resp.strip().split(";"):
                k, _, v = kv.partition("=")
                if k == name:
                    total += int(v)
                    seen = True
    except aerospike.exception.AerospikeError:
        return None
    assert seen, f"the servers have no statistic {name!r} in {context!r}"
    return total


def retrying(fn, timeout=30):
    """A client operation across a node failure (timeouts until the client
    has the new partition map)."""
    deadline = time.time() + timeout
    while True:
        try:
            return fn()
        except aerospike.exception.RecordNotFound:
            return None
        except aerospike.exception.AerospikeError:
            if time.time() > deadline:
                raise
            time.sleep(0.3)


def test_cluster_view():
    wait_ready()
    for dc in ("dc1", "dc2"):
        st = stats(dc)
        assert len({s["node_id"] for s in st}) == CLUSTER_NODES
        assert sum(s["masters"] for s in st) == N_PARTITIONS
        assert all(s["masters"] > 0 for s in st)


def test_each_record_shipped_once_by_its_master(c1, c2, set_name):
    wait_ready()
    before = [s["peers"][0]["records_shipped"] for s in stats("dc1")]
    n = 3000
    for i in range(n):
        c1.put((NS, set_name, i), {"v": i})
    wait_until(lambda: count(c2, set_name) == n, timeout=60, interval=0.5,
               msg="dc2 has every record")
    after = [s["peers"][0]["records_shipped"] for s in stats("dc1")]
    deltas = [a - b for a, b in zip(after, before)]
    # RF 2: a replica must not ship too (that would be ~2n).
    assert n <= sum(deltas) <= n * 1.2, deltas
    assert all(d > 0 for d in deltas), deltas  # every master ships its part


def test_safe_point_waits_for_every_node(c1, c2, set_name):
    wait_ready()
    slow = daemon_hosts("dc1")[1]
    keys = [(NS, set_name, i) for i in range(300)]
    for k in keys:
        c1.put(k, {"v": 1})
    wait_until(lambda: count(c2, set_name) == len(keys), timeout=60,
               msg="seeded")
    daemon_pause(slow, True)
    try:
        frozen = daemon_stats(slow)["peers"][0]["lst"]
        for k in keys:
            c1.remove(k)
        time.sleep(8)
        for s in stats("dc1"):
            # Every node's safe point stays below the paused node's progress,
            # so no node drops a tombstone that node has not shipped yet.
            assert 0 < s["safe_lut"] <= frozen, (s["node_id"], s["safe_lut"], frozen)
            assert s["peers"][0]["cluster_lst"] <= frozen
        # The paused node's deletes have not reached dc2 yet.
        assert count(c2, set_name) > 0
    finally:
        daemon_pause(slow, False)
    wait_until(lambda: count(c2, set_name) == 0, timeout=60,
               msg="every delete reached dc2")
    wait_until(lambda: all(s["safe_lut"] > frozen for s in stats("dc1")),
               timeout=30, msg="safe point moves again")


def test_master_failure_hands_over_unshipped_changes(docker_client, c1, c2,
                                                     set_name):
    wait_ready()
    victim = daemon_hosts("dc1")[0]          # server-dc1-n1
    n = 2000
    daemon_pause(victim, True)               # its node's changes stay unshipped
    for i in range(n):
        c1.put((NS, set_name, i), {"v": i})
    time.sleep(3)
    shipped = count(c2, set_name)
    assert shipped < n                       # n1's share is missing at dc2
    stop_node(docker_client, "dc1", 1)       # ... and n1 dies with it
    try:
        # The replicas take over n1's partitions and ship them from the
        # cluster floor (n1's last published progress).
        wait_until(lambda: count(c2, set_name) == n, timeout=90, interval=1,
                   msg="dc2 got n1's unshipped changes")
        alive = stats_alive("dc1", 1)
        assert sum(s["peers"][0]["gain_recoveries"] for s in alive) > 0
        # The bed pages scans after 2 digests per partition - the paging
        # path took part in shipping n1's share.
        assert sum(s["scan_paged_partitions"] for s in alive) > 0
    finally:
        start_node(docker_client, "dc1", 1)
    wait_ready(180)
    assert count(c1, set_name) == n
    assert dump_set(c1, set_name) == dump_set(c2, set_name)


@pytest.mark.slow
def test_node_returns_after_deletes(docker_client, c1, c2, set_name):
    # n1 (persistent) is away while records are deleted and comes back -
    # with its live copies - before the cemeteries are collected (within
    # departed-safe-grace-ms): the cemeteries win over them, on every copy,
    # and nothing comes back once they are collected either.
    wait_ready()
    n = 300
    keys = [(NS, set_name, i) for i in range(n)]
    for k in keys:
        c1.put(k, {"v": 1})
    wait_until(lambda: count(c2, set_name) == n, timeout=60,
               msg="records at dc2")
    stop_node(docker_client, "dc1", 1)
    try:
        time.sleep(3)
        for k in keys:
            retrying(lambda: c1.remove(k))
        wait_until(lambda: count(c2, set_name) == 0, timeout=60,
                   msg="deletes at dc2")
    finally:
        start_node(docker_client, "dc1", 1)
    wait_ready(180)
    wait_until(lambda: server_stat(c1, "cluster_size") == CLUSTER_NODES ** 2
               and server_stat(c1, "migrate_partitions_remaining") == 0,
               timeout=120, interval=1, msg="dc1 migrations done")
    assert count(c1, set_name) == 0
    for k in keys:
        for replica in (aerospike.POLICY_REPLICA_MASTER,
                        aerospike.POLICY_REPLICA_ANY,
                        aerospike.POLICY_REPLICA_ANY):
            assert c1.exists(k, {"replica": replica})[1] is None
    wait_until(lambda: server_stat(c1, "tombstones", f"namespace/{NS}") == 0
               and server_stat(c2, "tombstones", f"namespace/{NS}") == 0,
               timeout=180, interval=1, msg="cemeteries collected")
    assert count(c1, set_name) == 0
    assert count(c2, set_name) == 0


@pytest.mark.slow
def test_node_returns_with_older_copies(docker_client, c1, c2, set_name):
    # DC1's nodes keep their data over a restart (memory + file). n1 is away
    # while records are deleted, their cemeteries collected (it is gone for
    # longer than departed-safe-grace-ms) and the records created again. Back,
    # it holds older copies with the longer history (generation 5 against 1):
    # the later version has to win the migrations - or DC1 is left with
    # values DC2 replaced long ago.
    wait_ready()
    n = 300
    keys = [(NS, set_name, i) for i in range(n)]
    for g in range(5):
        for k in keys:
            c1.put(k, {"v": "old", "g": g})
    wait_until(lambda: count(c2, set_name) == n, timeout=60,
               msg="records at dc2")
    stop_node(docker_client, "dc1", 1)
    try:
        time.sleep(3)
        for k in keys:
            retrying(lambda: c1.remove(k))
        wait_until(lambda: count(c2, set_name) == 0, timeout=60,
                   msg="deletes at dc2")
        wait_until(lambda: server_stat(c1, "tombstones", f"namespace/{NS}") == 0
                   and server_stat(c2, "tombstones", f"namespace/{NS}") == 0,
                   timeout=180, interval=1,
                   msg="cemeteries collected while n1 is away")
        for k in keys:
            retrying(lambda: c1.put(k, {"v": "new"}))
        want = {bytes(aerospike.calc_digest(*k)): {"v": "new"} for k in keys}
        wait_until(lambda: dump_set(c2, set_name) == want, timeout=60,
                   msg="new records at dc2")
    finally:
        start_node(docker_client, "dc1", 1)
    wait_ready(180)
    wait_until(lambda: server_stat(c1, "cluster_size") == CLUSTER_NODES ** 2
               and server_stat(c1, "migrate_partitions_remaining") == 0,
               timeout=120, interval=1, msg="dc1 migrations done")
    assert dump_set(c1, set_name) == want
    assert dump_set(c2, set_name) == want
    # Every copy, not only the masters' (a replica that kept its old copy
    # would bring it back at the next failover).
    for k in keys:
        for replica in (aerospike.POLICY_REPLICA_MASTER,
                        aerospike.POLICY_REPLICA_ANY,
                        aerospike.POLICY_REPLICA_ANY):
            assert c1.get(k, {"replica": replica})[2] == {"v": "new"}


def test_remote_node_restart_is_not_a_full_resync(docker_client, c1, c2,
                                                  set_name):
    wait_ready()
    epochs = {s["peers"][0]["remote_epoch"] for s in stats("dc1")}
    assert len(epochs) == 1
    # Memory storage: the restarted node comes back empty - its replicas
    # still hold everything, so the cluster did not lose data.
    container(docker_client, "daemon", "dc2", 3).stop(timeout=5)
    container(docker_client, "server", "dc2", 3).restart(timeout=5)
    srv = container(docker_client, "server", "dc2", 3)
    wait_until(lambda: (srv.reload() or True) and
               srv.attrs["State"].get("Health", {}).get("Status") == "healthy",
               timeout=60, interval=1)
    container(docker_client, "daemon", "dc2", 3).restart(timeout=5)
    wait_ready(180)
    assert {s["peers"][0]["remote_epoch"] for s in stats("dc1")} == epochs
    for i in range(500):
        c1.put((NS, set_name, i), {"v": i})
    wait_until(lambda: count(c2, set_name) == 500, timeout=60,
               msg="replication after the restart")


def test_converges_under_load_with_node_restart(docker_client, c1, c2, set_name):
    wait_ready()
    rnd = random.Random(5)
    keys = 1500
    deadline = time.time() + 20
    restarted = False
    t0 = time.time()
    while time.time() < deadline:
        c = rnd.choice((c1, c2))
        k = (NS, set_name, rnd.randrange(keys))
        r = rnd.random()
        try:
            if r < 0.6:
                c.put(k, {rnd.choice("abcd"): rnd.randrange(1000)})
            elif r < 0.75:
                c.put(k, {rnd.choice("abcd"): aerospike.null()})
            else:
                c.remove(k)
        except (aerospike.exception.RecordNotFound,
                aerospike.exception.BinNotFound):
            pass
        except aerospike.exception.AerospikeError:
            pass  # node going away - client retries next op
        if not restarted and time.time() - t0 > 6:
            restarted = True
            stop_node(docker_client, "dc1", 3)
            start_node(docker_client, "dc1", 3)
    wait_ready(180)

    def same():
        d1, d2 = dump_set(c1, set_name), dump_set(c2, set_name)
        return (d1, d2) if d1 == d2 else None

    d1, _ = wait_until(same, timeout=120, interval=1, msg="DC1 == DC2")
    assert len(d1) > 0


def test_cluster_stable_holds_only_after_migrations(docker_client, c1, c2, set_name):
    """The gate every test and the upgrade scenario waits on before taking
    the next node down: it must not open while the node that came back is
    still being given its partitions (with replication factor 2 the next
    stop would lose them)."""
    wait_ready()
    for i in range(3000):
        c2.put((NS, set_name, i), {"v": i, "pad": "x" * 200})
    wait_until(lambda: count(c1, set_name) == 3000, timeout=60, msg="shipped to dc1")
    assert cluster_stable(c2, CLUSTER_NODES)

    def migrating():
        ctx = f"namespace/{NS}"
        tx = server_stat(c2, "migrate_tx_partitions_remaining", ctx)
        rx = server_stat(c2, "migrate_rx_partitions_remaining", ctx)
        return None if tx is None or rx is None else tx + rx

    stop_node(docker_client, "dc2", 2)           # memory only: it returns empty
    try:
        wait_until(lambda: server_stat(c2, "cluster_size") == (CLUSTER_NODES - 1) ** 2
                   and migrating() == 0, timeout=60, interval=0.5,
                   msg="dc2 settled without n2")
        assert not cluster_stable(c2, CLUSTER_NODES)        # a node is missing
    finally:
        container(docker_client, "server", "dc2", 2).start()
    saw_migrating = opened_early = False
    deadline = time.time() + 120
    while time.time() < deadline:
        stable = cluster_stable(c2, CLUSTER_NODES)
        left = migrating()
        if left:
            saw_migrating = True
            opened_early |= stable
        if stable:
            break
        time.sleep(0.05)
    container(docker_client, "daemon", "dc2", 2).restart(timeout=5)
    assert stable, "dc2 did not become stable again"
    assert saw_migrating, "n2 had nothing to get back - the check was not exercised"
    assert not opened_early, "cluster_stable held while partitions were still migrating"
    assert migrating() == 0
    wait_ready(180)
    wait_until(lambda: count(c2, set_name) == 3000, timeout=60, msg="dc2 whole again")


def _metrics(host):
    with urllib.request.urlopen(f"http://{host}:9146/metrics", timeout=5) as r:
        assert r.headers["Content-Type"].startswith("text/plain")
        text = r.read().decode()
    out = {}
    for line in text.splitlines():
        if line.startswith("#") or not line.strip():
            continue
        name_labels, value = line.rsplit(" ", 1)
        out[name_labels] = float(value)
    return text, out


def test_prometheus_metrics():
    wait_ready()
    masters = 0
    for h in daemon_hosts("dc1"):
        text, m = _metrics(h)
        for name in ("up", "cluster_size", "master_partitions", "safe_lut_lag_seconds",
                     "peer_connected", "peer_lag_seconds", "peer_cluster_lag_seconds",
                     "peer_nodes_reporting", "peer_records_shipped_total",
                     "inbound_records_total", "tombstones"):
            assert f"# TYPE aerospike_ce_xdr_{name} " in text, name

        def one(name):
            vals = [v for k, v in m.items() if k.startswith(f"aerospike_ce_xdr_{name}{{")]
            assert len(vals) == 1, (name, vals)
            return vals[0]

        assert one("up") == 1
        assert one("cluster_size") == CLUSTER_NODES
        assert one("peer_connected") == 1
        assert one("peer_nodes_reporting") == CLUSTER_NODES
        assert one("peer_lag_seconds") < 10
        masters += one("master_partitions")
        assert any('result="applied"' in k for k in m)
        assert all('dc="dc1"' in k and 'peer="dc2"' in k
                   for k in m if k.startswith("aerospike_ce_xdr_peer_"))
    assert masters == N_PARTITIONS


def _prom(path, **params):
    url = os.environ["PROMETHEUS_URL"] + path
    if params:
        url += "?" + urllib.parse.urlencode(params)
    with urllib.request.urlopen(url, timeout=5) as r:
        return json.loads(r.read())["data"]


def test_prometheus_scrapes_and_evaluates_rules():
    try:
        _prom("/api/v1/status/buildinfo")
    except Exception:
        pytest.skip("Prometheus not running (--profile monitoring)")
    wait_ready()

    def scraped():
        res = _prom("/api/v1/query", query='up{job="aerospike-ce-xdr"}')["result"]
        return len(res) == 2 * CLUSTER_NODES and all(r["value"][1] == "1" for r in res)

    wait_until(scraped, timeout=60, interval=2, msg="every daemon scraped")
    # Only the current nodes - series of nodes that restarted under a new
    # node-id linger for Prometheus' lookback window.
    ids = "|".join(s["node_id"] for dc in ("dc1", "dc2") for s in stats(dc))
    q = f'sum by (dc) (aerospike_ce_xdr_master_partitions{{node=~"{ids}"}})'

    def masters():
        res = _prom("/api/v1/query", query=q)["result"]
        return {r["metric"]["dc"]: float(r["value"][1]) for r in res} == \
            {"dc1": N_PARTITIONS, "dc2": N_PARTITIONS}

    # Scraped every 5 s - give it a few rounds after the restarts above.
    wait_until(masters, timeout=60, interval=2, msg="masters per DC in Prometheus")
    groups = _prom("/api/v1/rules")["groups"]
    rules = [r for g in groups if g["name"] == "aerospike-ce-xdr" for r in g["rules"]]
    assert len(rules) >= 10
    wait_until(lambda: all(r["health"] == "ok" and r.get("lastEvaluation", "").startswith("20")
                           for r in [x for g in _prom("/api/v1/rules")["groups"]
                                     for x in g["rules"]]),
               timeout=30, interval=2, msg="rules evaluated")
