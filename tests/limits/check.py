"""Checks of tests/limits/limits.sh against the nodes limits-n1..n<N>.

  check.py limits        the nine nodes of compose.yml are one cluster and serve
                         beyond the Community Edition's limits:
                           nodes        9 in one stable cluster          (CE: 8)
                           namespaces   3, all written and read          (CE: 2)
                           storage      "unique data" per node, as the server's
                                        own check counts it - device size /
                                        (2 x replication factor), summed over
                                        the namespaces - above 5 TiB / 8
  check.py stable N      nodes 1..N are one cluster of N, twice the same cluster
                         key, no migrations (waits up to 3 minutes)
  check.py write N       RECORDS records into every namespace
  check.py verify N      ... and every one of them is there, once
"""
import sys
import time

import aerospike

CE_NODES, CE_NAMESPACES, CE_NODE_STORAGE = 8, 2, 5 * 1024 ** 4 // 8
RECORDS = 1000
SET = "limits"

command = sys.argv[1]
NODES = 9 if command == "limits" else int(sys.argv[2])

client = aerospike.client({
    "hosts": [(f"limits-n{i}", 3000) for i in range(1, NODES + 1)],
    "policies": {"write": {"total_timeout": 5000, "max_retries": 3},
                 "read": {"total_timeout": 5000, "max_retries": 3}}}).connect()


def info(command):
    return {node: resp.strip().split("\t")[-1]
            for node, (err, resp) in client.info_all(command).items() if err is None and resp}


def stats(command):
    return [dict(kv.partition("=")[::2] for kv in resp.split(";")) for resp in info(command).values()]


def cluster_key():
    try:
        answers = info(f"cluster-stable:size={NODES};ignore-migrations=false")
    except aerospike.exception.AerospikeError:      # "unstable cluster", a node not there yet
        return None
    keys = set(answers.values())
    if len(answers) != NODES or len(keys) != 1 or "ERROR" in next(iter(keys)).upper():
        return None
    return keys.pop()


def wait_stable(timeout):
    deadline = time.time() + timeout
    while True:
        key = cluster_key()
        if key:
            time.sleep(0.5)
            if cluster_key() == key:
                return key
        if time.time() > deadline:
            sys.exit(f"FAIL: no stable cluster of {NODES} nodes within {timeout} s")
        time.sleep(1)


def namespaces():
    names = set(info("namespaces").values())
    assert len(names) == 1, names
    return names.pop().split(";")


def write(nss):
    for ns in nss:
        for i in range(RECORDS):
            client.put((ns, SET, i), {"v": i, "pad": "x" * 100})


def verify(nss):
    """Every record read back; the masters add up - and are on every node."""
    out = {}
    for ns in nss:
        read = 0
        for i in range(RECORDS):
            try:
                read += client.get((ns, SET, i))[2]["v"] == i
            except aerospike.exception.RecordNotFound:
                pass
        masters = [int(s["master_objects"]) for s in stats(f"namespace/{ns}")]
        assert read == RECORDS and sum(masters) == RECORDS, (ns, read, masters)
        assert len(masters) == NODES and min(masters) > 0, (ns, masters)
        out[ns] = masters
    return out


if command == "stable":
    t0 = time.time()
    print(f"one cluster of {NODES}, no migrations (key {wait_stable(180)}, {time.time() - t0:.0f} s)")
elif command == "write":
    write(namespaces())
    print(f"{RECORDS} records written to each of {', '.join(namespaces())}")
elif command == "verify":
    for ns, masters in verify(namespaces()).items():
        print(f"{ns}: {RECORDS} records read back, masters on all {NODES} nodes ({min(masters)}..{max(masters)} per node)")
elif command == "limits":
    key = wait_stable(120)
    sizes = [s["cluster_size"] for s in stats("statistics")]
    assert sizes == [str(NODES)] * NODES and NODES > CE_NODES, sizes
    print(f"nodes: {NODES} in one cluster (key {key}); the Community Edition allows {CE_NODES}")

    nss = namespaces()
    assert len(nss) > CE_NAMESPACES, nss
    print(f"namespaces: {len(nss)} on every node ({', '.join(nss)}); the Community Edition allows {CE_NAMESPACES}")

    unique = {}
    for ns in nss:
        for node, resp in info(f"namespace/{ns}").items():
            st = dict(kv.partition("=")[::2] for kv in resp.split(";"))
            unique[node] = unique.get(node, 0) + int(st["data_total_bytes"]) // (2 * int(st["replication-factor"]))
    assert len(unique) == NODES and min(unique.values()) > CE_NODE_STORAGE, unique
    print(f"storage: {min(unique.values()) / 1024 ** 3:.0f} GiB of unique data configured per node; "
          f"the Community Edition allows {CE_NODE_STORAGE / 1024 ** 3:.0f} GiB")

    write(nss)
    for ns, masters in verify(nss).items():
        print(f"{ns}: {RECORDS} records written and read back, masters on all {NODES} nodes "
              f"({min(masters)}..{max(masters)} per node)")
else:
    sys.exit(f"unknown command {command}")
print("OK")
