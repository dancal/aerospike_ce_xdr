"""Beyond the Community Edition's limits (docker-compose.cluster10.yml,
CLUSTER_NODES=10): the server patch raises the cluster size from 8 nodes to
256 and the namespaces from 2 to 32, and drops the limit on a node's storage.
Here: two 10-node clusters with 3 namespaces each, replicating namespace
"test" - the rest of the suite runs on the same bed. A node's storage above
the limit is tests/limits/limits.sh (./verify.sh limits).
"""

import aerospike
import pytest

from chaos import cluster_stable
from conftest import (CLUSTER_NODES, NS, daemon_hosts, daemon_stats, get_bins,
                      wait_until)

CE_NODES, CE_NAMESPACES = 8, 2
N_PARTITIONS = 4096
EXTRA = ("second", "third")      # config/cluster10: not replicated between the DCs
RECORDS = 2000

pytestmark = pytest.mark.skipif(CLUSTER_NODES <= CE_NODES,
                                reason="needs the 10-node bed (docker-compose.cluster10.yml)")


def info(client, command):
    """The answer of every node the client sees."""
    out = {}
    for node, (err, resp) in client.info_all(command).items():
        assert err is None and resp, (command, node, err)
        out[node] = resp.strip().split("\t")[-1]
    return out


def ns_stats(client, ns):
    return [{k: v for k, _, v in (kv.partition("=") for kv in resp.split(";"))}
            for resp in info(client, f"namespace/{ns}").values()]


def test_more_nodes_than_the_community_edition(c1, c2):
    for dc, client in (("dc1", c1), ("dc2", c2)):
        wait_until(lambda: cluster_stable(client, CLUSTER_NODES), timeout=120, interval=1,
                   msg=f"{dc}: one cluster of {CLUSTER_NODES}, no migrations")
        sizes = [dict(kv.partition("=")[::2] for kv in resp.split(";"))["cluster_size"]
                 for resp in info(client, "statistics").values()]
        assert sizes == [str(CLUSTER_NODES)] * CLUSTER_NODES, (dc, sizes)
        # Every node masters partitions, and its daemon ships them.
        masters = [daemon_stats(h)["masters"] for h in daemon_hosts(dc)]
        assert len(masters) == CLUSTER_NODES and min(masters) > 0, (dc, masters)
        assert sum(masters) == N_PARTITIONS, (dc, masters)


def test_more_namespaces_than_the_community_edition(c1, c2, set_name):
    for client in (c1, c2):
        for names in info(client, "namespaces").values():
            assert names.split(";") == [NS, *EXTRA]
    assert len(EXTRA) + 1 > CE_NAMESPACES
    try:
        for ns in EXTRA:
            for i in range(RECORDS):
                c1.put((ns, set_name, i), {"v": i, "ns": ns})
        for ns in EXTRA:
            assert all(c1.get((ns, set_name, i))[2] == {"v": i, "ns": ns} for i in range(RECORDS))
            st = ns_stats(c1, ns)
            masters = [int(s["master_objects"]) for s in st]
            assert len(masters) == CLUSTER_NODES and min(masters) > 0, (ns, masters)
            assert sum(masters) == RECORDS, (ns, masters)
            # RF 2: every record has its replica on another node.
            wait_until(lambda: sum(int(s["prole_objects"]) for s in ns_stats(c1, ns)) == RECORDS,
                       timeout=60, interval=1, msg=f"{ns}: {RECORDS} replicas")

        # Only "test" crosses to the other DC: a record written to it after
        # the others has arrived, and theirs have not.
        c1.put((NS, set_name, "marker"), {"v": 1})
        wait_until(lambda: get_bins(c2, (NS, set_name, "marker")) == {"v": 1},
                   msg="the marker replicated to DC2")
        for ns in EXTRA:
            assert sum(int(s["objects"]) for s in ns_stats(c2, ns)) == 0, ns
    finally:
        for ns in EXTRA:
            try:
                c1.truncate(ns, set_name, 0)
            except aerospike.exception.AerospikeError:
                pass
