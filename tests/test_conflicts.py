"""Active-active conflicts while the WAN is partitioned (both daemons paused).

Bin-level last-writer-wins: concurrent edits of different bins both survive,
the same bin converges to the latest write, deletes win over older writes and
lose to newer ones (delete floor), replace behaves as delete-all + write.
"""

import time

import aerospike

from conftest import daemon_hosts, NS, get_bins, wait_until

GAP = 0.05  # seconds between "concurrent" writes, so stamps are ordered


def converge(c1, c2, k, want, timeout=20):
    try:
        wait_until(lambda: get_bins(c1, k) == want and get_bins(c2, k) == want,
                   timeout=timeout, msg=f"both DCs == {want}")
    except AssertionError as e:
        raise AssertionError(f"{e} - now dc1={get_bins(c1, k)} dc2={get_bins(c2, k)}")


def seed(c1, c2, k, bins):
    c1.put(k, bins)
    converge(c1, c2, k, bins)


def test_concurrent_different_bins_both_survive(c1, c2, set_name, paused):
    k = (NS, set_name, "diff-bins")
    seed(c1, c2, k, {"a": 0, "b": 0})
    paused(True)
    c1.put(k, {"a": 1})
    c2.put(k, {"b": 2})
    time.sleep(0.5)
    assert get_bins(c1, k) == {"a": 1, "b": 0}
    paused(False)
    converge(c1, c2, k, {"a": 1, "b": 2})


def test_concurrent_same_bin_latest_wins(c1, c2, set_name, paused):
    k = (NS, set_name, "same-bin")
    seed(c1, c2, k, {"x": 0})
    paused(True)
    c1.put(k, {"x": "dc1-older"})
    time.sleep(GAP)
    c2.put(k, {"x": "dc2-newer"})
    paused(False)
    converge(c1, c2, k, {"x": "dc2-newer"})

    paused(True)
    c2.put(k, {"x": "dc2-older"})
    time.sleep(GAP)
    c1.put(k, {"x": "dc1-newer"})
    paused(False)
    converge(c1, c2, k, {"x": "dc1-newer"})


def test_concurrent_create_on_both_sides(c1, c2, set_name, paused):
    k = (NS, set_name, "create-both")
    paused(True)
    c1.put(k, {"a": 1, "s": "dc1"})
    time.sleep(GAP)
    c2.put(k, {"b": 2, "s": "dc2"})
    paused(False)
    converge(c1, c2, k, {"a": 1, "b": 2, "s": "dc2"})


def test_delete_propagates(c1, c2, set_name):
    k = (NS, set_name, "del")
    seed(c1, c2, k, {"a": 1})
    c2.remove(k)
    converge(c1, c2, k, None)


def test_delete_then_newer_update_survives(c1, c2, set_name, paused):
    k = (NS, set_name, "del-then-upd")
    seed(c1, c2, k, {"a": 1, "b": 2})
    paused(True)
    c1.remove(k)
    time.sleep(GAP)
    c2.put(k, {"c": 3})  # after the delete -> survives, older bins don't
    paused(False)
    converge(c1, c2, k, {"c": 3})


def test_update_then_newer_delete_wins(c1, c2, set_name, paused):
    k = (NS, set_name, "upd-then-del")
    seed(c1, c2, k, {"a": 1, "b": 2})
    paused(True)
    c2.put(k, {"c": 3})
    time.sleep(GAP)
    c1.remove(k)  # newer than every bin -> record gone everywhere
    paused(False)
    converge(c1, c2, k, None)


def test_no_resurrection_by_stale_write(c1, c2, set_name, paused):
    k = (NS, set_name, "no-resurrect")
    seed(c1, c2, k, {"a": 1})
    paused(True, hosts=daemon_hosts("dc2"))  # only dc2 -> dc1 is cut
    c2.put(k, {"a": 2, "z": 9})  # stale: written before the delete below
    time.sleep(GAP)
    c1.remove(k)
    time.sleep(1.0)
    assert get_bins(c2, k) is None  # delete reached dc2 (newer than its write)
    paused(False, hosts=daemon_hosts("dc2"))
    time.sleep(2.0)
    converge(c1, c2, k, None)


def test_recreate_after_delete(c1, c2, set_name):
    k = (NS, set_name, "recreate")
    seed(c1, c2, k, {"a": 1, "b": 2})
    c1.remove(k)
    converge(c1, c2, k, None)
    c2.put(k, {"n": "new"})
    converge(c1, c2, k, {"n": "new"})


def test_replace_propagates(c1, c2, set_name):
    k = (NS, set_name, "replace")
    seed(c1, c2, k, {"a": 1, "b": 2})
    c1.put(k, {"z": 26}, policy={"exists": aerospike.POLICY_EXISTS_REPLACE})
    converge(c1, c2, k, {"z": 26})


def test_replace_vs_concurrent_newer_bin(c1, c2, set_name, paused):
    k = (NS, set_name, "replace-conc")
    seed(c1, c2, k, {"a": 1, "b": 2})
    paused(True)
    c1.put(k, {"z": 26}, policy={"exists": aerospike.POLICY_EXISTS_REPLACE})
    time.sleep(GAP)
    c2.put(k, {"c": 3})
    paused(False)
    converge(c1, c2, k, {"z": 26, "c": 3})


def test_bin_delete_vs_concurrent_older_update(c1, c2, set_name, paused):
    k = (NS, set_name, "bin-del-conc")
    seed(c1, c2, k, {"a": 1, "b": 2})
    paused(True)
    c2.put(k, {"b": 20})
    time.sleep(GAP)
    c1.put(k, {"b": aerospike.null()})  # newer bin delete wins
    paused(False)
    converge(c1, c2, k, {"a": 1})


def test_ttl_and_touch_propagate(c1, c2, set_name):
    k = (NS, set_name, "ttl")
    c1.put(k, {"a": 1}, meta={"ttl": 1000})
    wait_until(lambda: get_bins(c2, k) == {"a": 1})
    ttl2 = c2.get(k)[1]["ttl"]
    assert 990 <= ttl2 <= 1000, ttl2
    c1.touch(k, 5000)
    wait_until(lambda: c2.get(k)[1]["ttl"] > 4900, msg="touched ttl on dc2")
    assert get_bins(c2, k) == {"a": 1}


def test_expiry_both_sides(c1, c2, set_name):
    k = (NS, set_name, "expire")
    c2.put(k, {"a": 1}, meta={"ttl": 2})
    wait_until(lambda: get_bins(c1, k) == {"a": 1})
    time.sleep(3)
    converge(c1, c2, k, None, timeout=15)
