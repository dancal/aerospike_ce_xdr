"""Randomized active-active workload - both DCs must end up identical."""

import random
import threading
import time

import aerospike

from conftest import NS, dump_set, wait_until

N_KEYS = 150
N_OPS = 1500
BINS = ["a", "b", "c", "d", "e"]


def _workload(client, set_name, seed, errors):
    rnd = random.Random(seed)
    for _ in range(N_OPS):
        k = (NS, set_name, rnd.randrange(N_KEYS))
        r = rnd.random()
        try:
            if r < 0.55:
                client.put(k, {rnd.choice(BINS): rnd.randrange(1_000_000)
                               for _ in range(rnd.randint(1, 3))})
            elif r < 0.70:
                client.put(k, {rnd.choice(BINS): aerospike.null()})
            elif r < 0.80:
                client.remove(k)
            elif r < 0.90:
                client.put(k, {"r": rnd.randrange(100)},
                           policy={"exists": aerospike.POLICY_EXISTS_REPLACE})
            else:
                client.put(k, {"s": "x" * rnd.randrange(1, 200)})
        except (aerospike.exception.RecordNotFound,
                aerospike.exception.BinNotFound):
            pass  # bin delete / remove / replace-only on a missing record
        except Exception as e:  # anything else is a failure
            errors.append(repr(e))


def _run(c1, c2, set_name, pause_mid=None):
    errors = []
    t1 = threading.Thread(target=_workload, args=(c1, set_name, 1, errors))
    t2 = threading.Thread(target=_workload, args=(c2, set_name, 2, errors))
    t1.start()
    t2.start()
    if pause_mid:
        pause_mid()
    t1.join()
    t2.join()
    assert not errors, errors[:5]

    def same():
        d1, d2 = dump_set(c1, set_name), dump_set(c2, set_name)
        return d1 == d2 and (d1, d2)

    d1, _ = wait_until(same, timeout=60, interval=0.5, msg="DC1 == DC2")
    return d1


def test_random_active_active_converges(c1, c2, set_name):
    d = _run(c1, c2, set_name)
    assert len(d) > 0


def test_random_with_partition_converges(c1, c2, set_name, paused):
    def partition():
        time.sleep(0.3)
        paused(True)
        time.sleep(2.0)
        paused(False)

    d = _run(c1, c2, set_name, pause_mid=partition)
    assert len(d) > 0
