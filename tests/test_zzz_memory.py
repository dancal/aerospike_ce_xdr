"""Memory must not grow with work that leaves nothing behind.

Every cycle does the same: reconnects, records written at both DCs, bins
deleted, records replaced, a burst of large records, everything deleted and
collected (tombstones raided) - on fresh keys each time, so anything kept per
key shows as growth. After the warm-up cycles the daemons' anonymous memory,
file descriptors and threads and the servers' heap in use must stay where
they are.

Off by default (minutes): MEM_CYCLES=6 [MEM_RECORDS=10000] - `verify.sh
memory`. No queries here on purpose: a finished query stays in the server's
job history and counts as heap.
"""

import os
import time
import uuid

import aerospike
import pytest

from conftest import ALL_DAEMONS, NS, daemon_pause, daemon_stats, wait_until
from memstat import daemon_mem, info_sum, nodes, ns_stat, server_heap, set_objects

CYCLES = int(os.environ.get("MEM_CYCLES") or 0)
RECORDS = int(os.environ.get("MEM_RECORDS") or 10000)
BIG = int(os.environ.get("MEM_BIG") or 30)               # 400 KB records per cycle
WARMUP = 2
# Growth allowed after the warm-up cycles (kB). A server with a device
# namespace gets more: it runs five service threads per CPU instead of one,
# every thread keeps allocator caches, and they fill as connections come and
# go (the reconnects of each cycle land on other threads). That is the stock
# server: stock CE 8.1.2.5 without XDR, on the same writes and deletes, stays
# flat with one connection and grows by tens of MB - slowing down - with a new
# connection every 200 operations. Over 24 cycles here the device server
# stopped growing after about 15, the memory-engine server after about 6.
DAEMON_KB = int(os.environ.get("MEM_DAEMON_KB") or 4096)
SERVER_KB = int(os.environ.get("MEM_SERVER_KB") or 3072)
SERVER_DEVICE_KB = int(os.environ.get("MEM_SERVER_DEVICE_KB") or 16384)

pytestmark = pytest.mark.skipif(CYCLES < WARMUP + 2,
                                reason="memory check - MEM_CYCLES=6 (verify.sh memory)")

REPLACE = {"exists": aerospike.POLICY_EXISTS_CREATE_OR_REPLACE}


def _post_write_cache(client, value=None):
    """storage-engine device keeps the last written blocks (256 MiB by
    default) - heap that fills up over the first minutes, not a leak.
    Returns the configured value (None: not a device namespace)."""
    cur = None
    for _, (_err, resp) in client.info_all(f"get-config:context=namespace;id={NS}").items():
        for kv in resp.strip().split(";"):
            k, _, v = kv.partition("=")
            if k == "storage-engine.post-write-cache":
                cur = v
    if cur is not None and value is not None:
        for _, (_err, resp) in client.info_all(
                f"set-config:context=namespace;id={NS};post-write-cache={value}").items():
            assert resp.strip().lower() == "ok", resp
    return cur


def _cycle(c1, c2, n):
    st = "mem" + uuid.uuid4().hex[:8]

    def objects(c, want):
        # The cycle's own set - the namespace's count also has the daemons'
        # records (_ce_xdr), which appear as a fresh bed starts shipping.
        return set_objects(c, st) == want

    # reconnects
    for _ in range(15):
        for h in ALL_DAEMONS:
            daemon_pause(h, True)
        time.sleep(0.1)
        for h in ALL_DAEMONS:
            daemon_pause(h, False)
        time.sleep(0.25)

    # records of every particle type, written at both DCs
    for i in range(n):
        (c1 if i % 2 == 0 else c2).put((NS, st, i), {
            "a": i, "b": "x" * 100, "c": [i, i + 1], "d": {"k": i}, "e": 1.5,
            "f": bytearray(b"z" * 50)})
    wait_until(lambda: objects(c1, n) and objects(c2, n), timeout=180, interval=0.5,
               msg="records replicated")
    # bins deleted and added at the other DC, records replaced
    for i in range(0, n, 3):
        (c2 if i % 2 == 0 else c1).put((NS, st, i), {"b": aerospike.null(), "g": i})
    for i in range(1, n, 7):
        c1.put((NS, st, i), {"only": i}, policy=REPLACE)
    # a burst of large records (response budgets, large buffers)
    big = "L" * 400_000
    for i in range(BIG):
        (c1 if i % 2 == 0 else c2).put((NS, st, f"big{i}"), {"v": big, "i": i})
    wait_until(lambda: objects(c1, n + BIG) and objects(c2, n + BIG), timeout=180, interval=0.5,
               msg="large records replicated")
    time.sleep(2)
    # everything deleted (cemeteries at both DCs) and collected
    for i in range(n):
        try:
            (c1 if i % 3 == 0 else c2).remove((NS, st, i))
        except aerospike.exception.RecordNotFound:
            pass
    for i in range(BIG):
        (c2 if i % 2 == 0 else c1).remove((NS, st, f"big{i}"))
    # A delete leaves a cemetery where it ran, at once; both DCs are rid of
    # theirs only after every delete arrived at the other DC and was collected.
    wait_until(lambda: ns_stat(c1, "tombstones") == 0 and ns_stat(c2, "tombstones") == 0,
               timeout=300, interval=1, msg="deletes replicated, tombstones collected")
    wait_until(lambda: objects(c1, 0) and objects(c2, 0), timeout=60, interval=0.5,
               msg="nothing left of the cycle's records")
    wait_until(lambda: all(p["connected"] and not p["recovering"] and p["ring_backlog"] == 0
                           for h in ALL_DAEMONS for p in daemon_stats(h)["peers"]),
               timeout=60, msg="daemons idle")
    time.sleep(4)


def test_memory_stays_flat(docker_client, c1, c2):
    saved = {c: _post_write_cache(c, 0) for c in (c1, c2)}
    rows = []
    try:
        for cyc in range(1, CYCLES + 1):
            _cycle(c1, c2, RECORDS)
            row = {f"daemon-{n}": daemon_mem(docker_client, n) for n in nodes()}
            row["heap"] = {"dc1": server_heap(c1), "dc2": server_heap(c2)}
            rows.append(row)
            print(f"\ncycle {cyc}/{CYCLES}: " + "  ".join(
                f"{k[7:]} {v['anon'] / 1024:.1f}MB/{v['fds']}fd/{v['threads']}thr"
                for k, v in row.items() if k != "heap") +
                f"  server heap dc1 {row['heap']['dc1'] / 1024:.1f}MB dc2 "
                f"{row['heap']['dc2'] / 1024:.1f}MB", flush=True)
    finally:
        for c, v in saved.items():
            if v is not None:
                _post_write_cache(c, v)

    ref, last = rows[WARMUP - 1], rows[-1]
    problems = []
    for name in (k for k in ref if k != "heap"):
        grew = last[name]["anon"] - ref[name]["anon"]
        if grew > DAEMON_KB:
            problems.append(f"{name}: anonymous memory +{grew} kB over "
                            f"{CYCLES - WARMUP} cycles (limit {DAEMON_KB})")
        for what in ("fds", "threads"):
            if last[name][what] > ref[name][what]:
                problems.append(f"{name}: {what} {ref[name][what]} -> {last[name][what]}")
    for dc, c in (("dc1", c1), ("dc2", c2)):
        grew = last["heap"][dc] - ref["heap"][dc]
        limit = SERVER_KB if saved[c] is None else SERVER_DEVICE_KB
        if grew > limit:
            problems.append(f"server {dc}: heap in use +{grew} kB over "
                            f"{CYCLES - WARMUP} cycles (limit {limit})")
    assert not problems, "\n".join(problems)
    assert info_sum(c1, "client_connections") < 500
