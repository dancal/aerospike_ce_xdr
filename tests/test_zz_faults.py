"""Fault handling: daemon restart (checkpoint recovery, clean stop), tombstone
collection, server restart with its data (cold start of the file-backed dc1)
and without (full resync of the in-memory dc2). Named zz_ so it runs last -
it restarts containers.
"""

import time

import aerospike

from conftest import (NS, DC1, DC2, PREFIX, connect, daemon_stats, dump_set,
                      get_bins, wait_until)

import pytest as _pytest  # noqa: E402
from conftest import CLUSTER_NODES as _CN  # noqa: E402

pytestmark = _pytest.mark.skipif(_CN > 0, reason="single-node bed (see test_cluster.py)")


def _daemon(docker_client, dc):
    return docker_client.containers.get(f"{PREFIX}-daemon-{dc}")


def _server(docker_client, dc):
    return docker_client.containers.get(f"{PREFIX}-server-{dc}")


def _wait_connected():
    def ok():
        for h in (DC1, DC2):
            st = daemon_stats(h)
            if not all(p["connected"] and not p["recovering"] for p in st["peers"]):
                return False
        return True
    wait_until(ok, timeout=90, interval=0.5, msg="daemons reconnected")


def _ns_stat(client, name):
    """A namespace statistic, summed over the nodes."""
    total, seen = 0, False
    for _, (_err, resp) in client.info_all(f"namespace/{NS}").items():
        for kv in resp.strip().split(";"):
            k, _, v = kv.partition("=")
            if k == name:
                total += int(v)
                seen = True
    assert seen, f"the servers have no namespace statistic {name!r}"
    return total


def test_tombstones_collected_after_safe_point(c1, c2, set_name):
    keys = [(NS, set_name, i) for i in range(20)]
    for k in keys:
        c1.put(k, {"a": 1})
    wait_until(lambda: all(get_bins(c2, k) for k in keys))
    raided1 = daemon_stats(DC1)["raided"]
    raided2 = daemon_stats(DC2)["raided"]
    for k in keys:
        c2.remove(k)
    wait_until(lambda: all(get_bins(c1, k) is None for k in keys))
    # safe-lut passes the deletes after ~lst-margin, then the raider (5 s).
    wait_until(lambda: daemon_stats(DC1)["raided"] >= raided1 + len(keys) and
               daemon_stats(DC2)["raided"] >= raided2 + len(keys),
               timeout=60, interval=1, msg="cemeteries raided on both DCs")
    assert all(get_bins(c1, k) is None and get_bins(c2, k) is None for k in keys)


def test_daemon_restart_recovers_from_checkpoint(docker_client, c1, c2, set_name):
    d1 = _daemon(docker_client, "dc1")
    d1.stop(timeout=10)
    try:
        for i in range(500):
            c1.put((NS, set_name, i), {"v": i})
        c1.remove((NS, set_name, 0))
        time.sleep(1)
        assert get_bins(c2, (NS, set_name, 1)) is None  # nothing shipped
    finally:
        d1.start()
    _wait_connected()
    wait_until(lambda: dump_set(c1, set_name) == dump_set(c2, set_name) and
               len(dump_set(c2, set_name)) == 499, timeout=60, interval=0.5,
               msg="dc2 caught up after daemon restart")
    st = daemon_stats(DC1)
    assert st["peers"][0]["recoveries"] >= 1


def test_daemon_stops_cleanly(docker_client, c1, c2, set_name):
    # Stopped while batches are in flight: every thread is joined (exit 0,
    # not an abort), and what was not acknowledged is shipped again.
    d2 = _daemon(docker_client, "dc2")
    for i in range(3000):
        c1.put((NS, set_name, i), {"v": i})
    d2.stop(timeout=10)
    try:
        d2.reload()
        log = d2.logs(tail=30).decode()
        assert d2.attrs["State"]["ExitCode"] == 0, log
        assert "aerospike-ce-xdr stopped" in log
        assert "terminate called" not in log
    finally:
        d2.start()
    _wait_connected()
    wait_until(lambda: len(dump_set(c2, set_name)) == 3000, timeout=60, interval=0.5,
               msg="dc2 caught up after its daemon restarted")


def test_server_cold_start_keeps_xdr_state(docker_client, c1, c2, set_name):
    # dc1's namespace is file-backed: its node comes back with its records
    # and with what XDR keeps in them - who wrote them, the bin stamps, the
    # cemeteries of deleted records. No resync is needed, in either direction.
    def k(name):
        return (NS, set_name, name)

    for i in range(200):                       # dc2's writes - applied by XDR at dc1
        c2.put(k(f"x{i}"), {"a": i, "b": f"v{i}", "c": i * 2})
    for i in range(100):                       # dc1's own
        c1.put(k(f"l{i}"), {"a": i, "b": f"w{i}"})
    wait_until(lambda: get_bins(c1, k("x199")) and get_bins(c2, k("l99")), timeout=30)
    for i in range(50):                        # deleted at dc2 - cemeteries by XDR at dc1
        c2.remove(k(f"x{i}"))
    for i in range(20):                        # deleted at dc1
        c1.remove(k(f"l{i}"))
    for i in range(50, 80):                    # dc1 changes one bin of dc2's records
        c1.put(k(f"x{i}"), {"c": -i})
    wait_until(lambda: get_bins(c1, k("x49")) is None and get_bins(c2, k("l19")) is None and
               get_bins(c2, k("x79")) == {"a": 79, "b": "v79", "c": -79}, timeout=30)

    want = dump_set(c2, set_name)
    assert len(want) == 230 and dump_set(c1, set_name) == want
    tombstones = _ns_stat(c1, "tombstones")
    assert tombstones >= 70
    peer2 = daemon_stats(DC2)["peers"][0]

    _server(docker_client, "dc1").restart(timeout=30)
    _daemon(docker_client, "dc1").restart(timeout=10)  # rejoin new netns

    c1b = connect(DC1)
    try:
        # Read back from the file: the cemeteries too (nothing has been
        # raided yet - the safe point is not known this early). More than
        # before is fine: cemeteries raided earlier are still in the file.
        assert _ns_stat(c1b, "tombstones") >= tombstones
        assert dump_set(c1b, set_name) == want
        _wait_connected()

        # Records XDR had written take local writes again, bin by bin ...
        c1b.put(k("x100"), {"c": "local"})
        c1b.remove(k("x101"))
        # ... and the other DC's, in both directions.
        c2.put(k("x102"), {"b": "remote"})
        c2.put(k("l50"), {"n": 1})
        def d(name):  # dump_set() keys records by digest
            return bytes(aerospike.calc_digest(NS, set_name, name))

        want[d("x100")]["c"] = "local"
        del want[d("x101")]
        want[d("x102")]["b"] = "remote"
        want[d("l50")]["n"] = 1
        wait_until(lambda: dump_set(c1b, set_name) == want and
                   dump_set(c2, set_name) == want, timeout=60, interval=0.5,
                   msg="both DCs converged after dc1's cold start")
        # Nothing deleted came back anywhere.
        assert all(get_bins(c, k(f"x{i}")) is None for c in (c1b, c2) for i in range(50))
        assert all(get_bins(c, k(f"l{i}")) is None for c in (c1b, c2) for i in range(20))
        # dc1 kept its data and its cluster epoch: dc2 saw a link drop, not
        # a peer that lost its data - no recovery scan, no full resync.
        after = daemon_stats(DC2)["peers"][0]
        assert after["recoveries"] == peer2["recoveries"]
        assert after["remote_epoch"] == peer2["remote_epoch"]
    finally:
        c1b.close()


def test_server_restart_full_resync(docker_client, c1, c2, set_name):
    # Data originating in both DCs; dc2 (in-memory) then loses everything.
    for i in range(300):
        (c1 if i % 2 else c2).put((NS, set_name, i), {"v": i, "o": i % 2})
    wait_until(lambda: len(dump_set(c1, set_name)) == 300 and
               len(dump_set(c2, set_name)) == 300, timeout=60, interval=0.5)

    _server(docker_client, "dc2").restart(timeout=10)
    _daemon(docker_client, "dc2").restart(timeout=10)  # rejoin new netns

    c2b = connect(DC2)
    try:
        _wait_connected()
        # dc1 notices dc2's new server epoch and re-ships every bin - including
        # those dc2 itself had originated.
        wait_until(lambda: dump_set(c2b, set_name) == dump_set(c1, set_name),
                   timeout=90, interval=1, msg="dc2 restored from dc1")
        assert len(dump_set(c2b, set_name)) == 300
        assert get_bins(c2b, (NS, set_name, 10)) == {"v": 10, "o": 0}
        # And replication keeps working both ways afterwards.
        c2b.put((NS, set_name, "after"), {"x": 1})
        wait_until(lambda: get_bins(c1, (NS, set_name, "after")) == {"x": 1})
    finally:
        c2b.close()
