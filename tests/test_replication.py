"""Basic shipping in both directions, data types, keys, bin ops, no loops."""

import time

import aerospike
from aerospike_helpers.operations import list_operations as lops
from aerospike_helpers.operations import operations as ops

from conftest import NS, DC1, DC2, daemon_stats, get_bins, key_send, wait_until

ALL_TYPES = {
    "i": 42,
    "neg": -7,
    "s": "hello",
    "u": "유니코드",
    "f": 3.25,
    "b": bytearray(b"\x00\x01\xff"),
    "l": [1, "two", 3.0, [4]],
    "m": {"x": 1, "y": {"z": [1, 2]}},
    "t": True,
    "g": aerospike.GeoJSON({"type": "Point", "coordinates": [127.0, 37.5]}),
}


def test_dc1_to_dc2_all_types(c1, c2, set_name):
    k = (NS, set_name, "all-types")
    c1.put(k, ALL_TYPES, policy=key_send())
    got = dict(wait_until(lambda: get_bins(c2, k), msg="record on dc2"))
    want = dict(ALL_TYPES)
    # GeoJSON objects don't implement value equality - compare their JSON.
    assert got.pop("g").dumps() == want.pop("g").dumps()
    assert got == want
    assert get_bins(c1, k)["g"].dumps() == ALL_TYPES["g"].dumps()


def test_dc2_to_dc1(c1, c2, set_name):
    k = (NS, set_name, "reverse")
    c2.put(k, {"a": 1, "b": "x"})
    assert wait_until(lambda: get_bins(c1, k)) == {"a": 1, "b": "x"}


def test_user_key_is_shipped(c1, c2, set_name):
    k = (NS, set_name, "with-key")
    c1.put(k, {"a": 1}, policy=key_send())
    wait_until(lambda: get_bins(c2, k))
    (key, _, _) = c2.get(k)
    # Python client returns the stored user key only if the server has it.
    keys = [r[0][2] for r in c2.query(NS, set_name).results()]
    assert keys == ["with-key"]
    assert key[0] == NS and key[1] == set_name


def test_bin_merge_both_directions(c1, c2, set_name):
    k = (NS, set_name, "merge")
    c1.put(k, {"a": 1})
    wait_until(lambda: get_bins(c2, k) == {"a": 1})
    c2.put(k, {"b": 2})
    c1.put(k, {"c": 3})
    want = {"a": 1, "b": 2, "c": 3}
    wait_until(lambda: get_bins(c1, k) == want and get_bins(c2, k) == want,
               msg="merged bins on both sides")


def test_bin_delete_propagates(c1, c2, set_name):
    k = (NS, set_name, "bin-del")
    c1.put(k, {"a": 1, "b": 2})
    wait_until(lambda: get_bins(c2, k) == {"a": 1, "b": 2})
    c2.put(k, {"b": aerospike.null()})
    wait_until(lambda: get_bins(c1, k) == {"a": 1}, msg="bin delete on dc1")
    assert get_bins(c2, k) == {"a": 1}


def test_operate_increment_and_cdt(c1, c2, set_name):
    k = (NS, set_name, "ops")
    for _ in range(10):
        c1.increment(k, "n", 1)
    wait_until(lambda: (get_bins(c2, k) or {}).get("n") == 10)
    c2.operate(k, [lops.list_append("l", 1), lops.list_append("l", 2),
                   ops.write("s", "v")])
    want = {"n": 10, "l": [1, 2], "s": "v"}
    wait_until(lambda: get_bins(c1, k) == want and get_bins(c2, k) == want)


def test_no_ping_pong(c1, c2, set_name):
    k = (NS, set_name, "loop")
    c1.put(k, {"a": 1})
    wait_until(lambda: get_bins(c2, k) == {"a": 1})
    gen1 = c1.get(k)[1]["gen"]
    gen2 = c2.get(k)[1]["gen"]
    before = daemon_stats(DC2)["peers"][0]["records_shipped"]
    time.sleep(3)
    # The applied XDR write must not be shipped back, nor re-applied at dc1.
    assert c1.get(k)[1]["gen"] == gen1
    assert c2.get(k)[1]["gen"] == gen2
    assert daemon_stats(DC2)["peers"][0]["records_shipped"] == before


def test_reserved_floor_bin_rejected(c1, set_name):
    k = (NS, set_name, "reserved")
    try:
        c1.put(k, {"__xdr_floor__": 1})
        raise AssertionError("reserved bin write accepted")
    except aerospike.exception.AerospikeError as e:
        assert isinstance(e, (aerospike.exception.BinNameError,
                              aerospike.exception.BinNameError.__base__))


def test_many_records(c1, c2, set_name):
    n = 2000
    for i in range(n):
        (c1 if i % 2 else c2).put((NS, set_name, i), {"v": i, "src": i % 2})

    def all_there(c):
        return sum(1 for _ in c.query(NS, set_name).results()) == n

    wait_until(lambda: all_there(c1) and all_there(c2), timeout=60,
               interval=0.5, msg=f"{n} records on both DCs")
    assert get_bins(c1, (NS, set_name, 1234)) == {"v": 1234, "src": 0}
    assert get_bins(c2, (NS, set_name, 1235)) == {"v": 1235, "src": 1}
