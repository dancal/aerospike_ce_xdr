"""The oracle of the chaos / upgrade / rollback scenarios (chaos.py) must
catch what it is there for - a check that cannot fail checks nothing."""

import time

import aerospike

from chaos import Workload
from conftest import NS, wait_until

REPLACE = {"exists": aerospike.POLICY_EXISTS_CREATE_OR_REPLACE}


def _names(wl):
    return {name for name, _ in wl.check()}


def test_oracle_catches_reverts_resurrections_and_divergence(c1, c2, set_name, paused):
    wl = Workload({"dc1": c1, "dc2": c2}, set_name, seed=11, own_keys=40, shared_keys=40,
                  rate=200, big_values=False).start()
    time.sleep(3)
    wl.stop()
    wl.converge(timeout=60)
    assert wl.ops() > 500 and len(wl.own["dc1"]) > 5 and len(wl.own["dc2"]) > 5

    def key(name):
        return (NS, set_name, name)

    # A record of dc1 that changes behind its writer's back (a revert, a lost
    # update): wrong at both DCs once replicated.
    name = sorted(wl.own["dc1"])[0]
    c2.put(key(name), {"b0": "not what dc1 wrote"})
    wait_until(lambda: sum(n == name for n, _ in wl.check()) == 2, timeout=30,
               msg="the oracle reports the changed record at both DCs")
    c1.put(key(name), wl.own["dc1"][name], policy=REPLACE)
    wait_until(lambda: not wl.check(), timeout=30, msg="clean again")

    # A record dc1 removed that is back (a resurrection).
    gone = next(n for n in wl.own_names["dc1"] if n not in wl.own["dc1"])
    c2.put(key(gone), {"b1": 1})
    wait_until(lambda: sum(n == gone for n, _ in wl.check()) == 2, timeout=30,
               msg="the oracle reports the resurrected record")
    c1.remove(key(gone))
    wait_until(lambda: not wl.check(), timeout=30, msg="clean again")

    # A shared record with a value neither DC left there.
    shared = wl.shared_names[0]
    last = {dc: dict(wl.opinion[dc].get(shared, {})) for dc in ("dc1", "dc2")}
    c1.put(key(shared), {"b2": "invented"})
    wait_until(lambda: any(n == shared and "bin b2" in what for n, what in wl.check()),
               timeout=30, msg="the oracle reports the invented value")
    wl.opinion["dc1"].setdefault(shared, {})["b2"] = ["invented"]   # now dc1 did write it
    wait_until(lambda: not wl.check(), timeout=30, msg="clean again")
    assert last is not None

    # The DCs differ (replication stopped): reported as a difference.
    paused(True)
    time.sleep(0.5)
    c2.put(key(shared), {"b3": "only at dc2"})
    wl.opinion["dc2"].setdefault(shared, {})["b3"] = ["only at dc2"]
    assert any(n == shared and "differs" in what for n, what in wl.check())
    paused(False)
    wait_until(lambda: not wl.check(), timeout=30, msg="converged after resume")
