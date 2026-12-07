"""Real network outage longer than a minute (iptables blackhole between the DC
nodes, both directions) while both DCs keep taking writes, deletes and
conflicting updates. Runs last (slow, ~2.5 min).
"""

import random
import threading
import time

import aerospike
import pytest

from conftest import NS, DC1, DC2, daemon_stats, dump_set, wait_until
from netfault import NetFault

import pytest as _pytest  # noqa: E402
from conftest import CLUSTER_NODES as _CN  # noqa: E402

pytestmark = _pytest.mark.skipif(_CN > 0, reason="single-node bed (see test_cluster.py)")

OUTAGE_S = 75


def _workload(client, set_name, seed, stop, errors, counter):
    rnd = random.Random(seed)
    while not stop.is_set():
        k = (NS, set_name, rnd.randrange(400))
        r = rnd.random()
        try:
            if r < 0.6:
                client.put(k, {rnd.choice("abcde"): rnd.randrange(10**6), "w": seed})
            elif r < 0.75:
                client.put(k, {rnd.choice("abcde"): aerospike.null()})
            elif r < 0.85:
                client.remove(k)
            else:
                client.put(k, {"r": rnd.randrange(100)},
                           policy={"exists": aerospike.POLICY_EXISTS_REPLACE})
            counter[0] += 1
        except (aerospike.exception.RecordNotFound, aerospike.exception.BinNotFound):
            pass
        except Exception as e:
            errors.append(repr(e))
        time.sleep(0.002)


@pytest.mark.slow
def test_outage_over_one_minute_converges(c1, c2, set_name, docker_client):
    nf = NetFault(docker_client)
    nf.clear_all()
    stop, errors = threading.Event(), []
    n1, n2 = [0], [0]
    t1 = threading.Thread(target=_workload, args=(c1, set_name, 1, stop, errors, n1))
    t2 = threading.Thread(target=_workload, args=(c2, set_name, 2, stop, errors, n2))
    t1.start()
    t2.start()
    try:
        time.sleep(2)
        nf.partition()
        t_cut = time.time()
        # Both daemons must notice the dead link (blackhole, so via timeouts).
        wait_until(lambda: not daemon_stats(DC1)["peers"][0]["connected"] and
                   not daemon_stats(DC2)["peers"][0]["connected"],
                   timeout=40, interval=0.5, msg="outage detected")
        detect = time.time() - t_cut
        time.sleep(max(0, OUTAGE_S - (time.time() - t_cut)))
        # Lag alarm range reached, tombstones retained (safe point frozen).
        st1 = daemon_stats(DC1)
        assert st1["peers"][0]["lag_ms"] > 60000
        stop.set()
        t1.join()
        t2.join()
    finally:
        stop.set()
        nf.heal()
    t_heal = time.time()
    assert not errors, errors[:5]

    def same():
        d1, d2 = dump_set(c1, set_name), dump_set(c2, set_name)
        return d1 == d2 and len(d1)
    n = wait_until(same, timeout=120, interval=1, msg="DC1 == DC2 after heal")
    took = time.time() - t_heal
    print(f"\noutage {OUTAGE_S}s: writes dc1={n1[0]} dc2={n2[0]}, detect {detect:.1f}s, "
          f"converged {took:.1f}s after heal, {n} live records")

    # Safe point moves again -> tombstones from the outage get collected.
    wait_until(lambda: daemon_stats(DC1)["peers"][0]["lag_ms"] < 10000 and
               daemon_stats(DC2)["peers"][0]["lag_ms"] < 10000,
               timeout=60, msg="lag back to normal")
