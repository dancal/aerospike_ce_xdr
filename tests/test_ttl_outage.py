"""TTL interactions that matter most for long outages - reproduced quickly
with short TTLs.
"""

import time

from conftest import NS, get_bins, wait_until


def converge(c1, c2, k, want, timeout=20):
    try:
        wait_until(lambda: get_bins(c1, k) == want and get_bins(c2, k) == want,
                   timeout=timeout, msg=f"both DCs == {want}")
    except AssertionError as e:
        raise AssertionError(f"{e} - now dc1={get_bins(c1, k)} dc2={get_bins(c2, k)}")


def test_touch_on_non_origin_dc_propagates(c1, c2, set_name):
    # Bins originate in DC1; DC2 only extends the TTL.
    k = (NS, set_name, "touch-remote")
    c1.put(k, {"a": 1}, meta={"ttl": 1000})
    wait_until(lambda: get_bins(c2, k) == {"a": 1})
    c2.touch(k, 5000)
    wait_until(lambda: c1.get(k)[1]["ttl"] > 4900, msg="DC2 touch reached DC1")


def test_expired_on_one_side_updated_on_other(c1, c2, set_name, paused):
    # During an outage the record expires in DC1, while DC2 updates one bin
    # (and so extends the TTL). After healing both must hold the whole record.
    k = (NS, set_name, "expire-vs-update")
    c1.put(k, {"a": 1, "b": 1}, meta={"ttl": 8})
    wait_until(lambda: get_bins(c2, k) == {"a": 1, "b": 1})
    paused(True)
    c2.put(k, {"b": 2}, meta={"ttl": 3600})
    wait_until(lambda: get_bins(c1, k) is None, timeout=30, interval=0.5,
               msg="expired on DC1")
    paused(False)
    converge(c1, c2, k, {"a": 1, "b": 2})
    assert c1.get(k)[1]["ttl"] > 3500


def test_expired_on_both_sides_stays_gone(c1, c2, set_name, paused):
    k = (NS, set_name, "expire-both")
    c1.put(k, {"a": 1}, meta={"ttl": 6})
    wait_until(lambda: get_bins(c2, k) == {"a": 1})
    paused(True)
    wait_until(lambda: get_bins(c1, k) is None and get_bins(c2, k) is None,
               timeout=30, interval=0.5)
    paused(False)
    time.sleep(3)
    converge(c1, c2, k, None)


def test_ttl_reduction_propagates(c1, c2, set_name):
    # Never-expire -> 300 s on one DC must replicate (not be max-merged away).
    k = (NS, set_name, "ttl-reduce")
    c1.put(k, {"a": 1}, meta={"ttl": -1})
    wait_until(lambda: get_bins(c2, k) == {"a": 1})
    c1.put(k, {"a": 2}, meta={"ttl": 300})
    wait_until(lambda: get_bins(c2, k) == {"a": 2})
    wait_until(lambda: c2.get(k)[1]["ttl"] <= 300, msg="DC2 ttl reduced")


def test_ttl_last_writer_wins_after_outage(c1, c2, set_name, paused):
    # During an outage DC2 updates a bin keeping the TTL, then DC1 changes only
    # the TTL. The later TTL change wins on both sides; both bins survive.
    import aerospike
    k = (NS, set_name, "ttl-lww")
    c1.put(k, {"a": 1, "b": 1}, meta={"ttl": -1})
    wait_until(lambda: get_bins(c2, k) == {"a": 1, "b": 1})
    paused(True)
    c2.put(k, {"b": 2}, meta={"ttl": aerospike.TTL_DONT_UPDATE})
    time.sleep(0.05)
    c1.touch(k, 600)
    paused(False)
    converge(c1, c2, k, {"a": 1, "b": 2})
    wait_until(lambda: c1.get(k)[1]["ttl"] <= 600 and c2.get(k)[1]["ttl"] <= 600,
               msg="both DCs ttl ~600")


def test_read_touch_propagates(c1, c2, set_name):
    # A read that extends the TTL (read-touch-ttl-percent) is a write the
    # other DC has to see - of a record written here, and of one XDR applied.
    for origin, name in ((c1, "local"), (c2, "remote")):
        k = (NS, set_name, name)
        origin.put(k, {"a": 1}, meta={"ttl": 8})
        wait_until(lambda: get_bins(c1, k) and get_bins(c2, k))
    time.sleep(3)  # within 80% of the TTL from its end
    for name in ("local", "remote"):
        k = (NS, set_name, name)
        assert c2.exists(k)[1]["ttl"] <= 6
        c1.get(k, policy={"read_touch_ttl_percent": 80})  # the node touches it right after
        wait_until(lambda: c1.exists(k)[1]["ttl"] >= 7, timeout=5,
                   msg=f"read-touch of the {name} record on dc1")
        wait_until(lambda: c2.exists(k)[1]["ttl"] >= 7, timeout=10,
                   msg=f"read-touch of the {name} record on dc2")
