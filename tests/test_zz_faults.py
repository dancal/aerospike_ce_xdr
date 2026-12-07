"""Fault handling: daemon restart (checkpoint recovery), tombstone collection,
server restart with data loss (full resync). Named zz_ so it runs last - it
restarts containers.
"""

import time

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
