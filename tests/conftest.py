"""Shared fixtures for the CE XDR integration tests.

Topology (docker-compose.yml): server-dc1 (src-id 1) <-> server-dc2
(src-id 2), each with an aerospike-ce-xdr sidecar listening on <node>:3100.
With CLUSTER_NODES=N (docker-compose.cluster.yml) each DC is an N-node
cluster server-dcX-n1..nN with a sidecar per node.
"""

import json
import os
import socket
import struct
import time
import uuid

import aerospike
import pytest

NS = "test"
DC1 = os.environ.get("DC1_HOST", "server-dc1")
DC2 = os.environ.get("DC2_HOST", "server-dc2")
DAEMON_PORT = 3100  # peer port (TLS)
ADMIN_PORT = int(os.environ.get("ADMIN_PORT", "3101"))
PREFIX = os.environ.get("COMPOSE_PREFIX", "aerospike-ce-xdr")
CLUSTER_NODES = int(os.environ.get("CLUSTER_NODES", "0"))


def daemon_hosts(dc):
    """Every aerospike-ce-xdr of a DC ("dc1" / "dc2")."""
    if CLUSTER_NODES:
        return [f"server-{dc}-n{i}" for i in range(1, CLUSTER_NODES + 1)]
    return [DC1 if dc == "dc1" else DC2]


ALL_DAEMONS = daemon_hosts("dc1") + daemon_hosts("dc2")

F_STATS, F_STATS_REPLY, F_PAUSE, F_PAUSE_ACK = 7, 8, 9, 10


# ------------------------------------------------------------------------------
# aerospike-ce-xdr admin protocol (u32le len, u8 type, payload).
#

def _admin(host, ftype, payload=b""):
    with socket.create_connection((host, ADMIN_PORT), timeout=5) as s:
        s.sendall(struct.pack("<IB", len(payload) + 1, ftype) + payload)
        hdr = _recv(s, 5)
        ln, rtype = struct.unpack("<IB", hdr)
        body = _recv(s, ln - 1)
    return rtype, body


def _recv(s, n):
    buf = b""
    while len(buf) < n:
        chunk = s.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("aerospike-ce-xdr closed connection")
        buf += chunk
    return buf


def daemon_stats(host):
    rtype, body = _admin(host, F_STATS)
    assert rtype == F_STATS_REPLY
    (ln,) = struct.unpack("<I", body[:4])
    return json.loads(body[4:4 + ln])


def daemon_pause(host, on):
    rtype, _ = _admin(host, F_PAUSE, b"\x01" if on else b"\x00")
    assert rtype == F_PAUSE_ACK


# ------------------------------------------------------------------------------
# Helpers.
#

def wait_until(fn, timeout=20.0, interval=0.1, msg="condition"):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            last = fn()
            if last:
                return last
        except Exception as e:  # transient while daemons/servers restart
            last = e
        time.sleep(interval)
    raise AssertionError(f"timed out waiting for {msg} (last={last!r})")


def get_bins(client, key):
    try:
        return client.get(key)[2]
    except aerospike.exception.RecordNotFound:
        return None


def dump_set(client, set_name):
    # While a cluster rebalances (a node back with its data) a query can be
    # refused - "partition unavailable": the client's partition map lags the
    # cluster by a tend interval. Stock behaviour - asked again.
    deadline = time.time() + 20
    while True:
        out = {}
        try:
            for rec in client.query(NS, set_name).results():
                key, _, bins = rec
                out[key[2] if key[2] is not None else bytes(key[3])] = bins
            return out
        except aerospike.exception.ClusterError:
            if time.time() > deadline:
                raise
            time.sleep(0.5)


def connect(host, retries=60):
    last = None
    for _ in range(retries):
        try:
            return aerospike.client({"hosts": [(host, 3000)],
                                     "policies": {"timeout": 5000}}).connect()
        except Exception as e:
            last = e
            time.sleep(1)
    raise last


@pytest.fixture(scope="session")
def c1():
    c = connect(DC1)
    yield c
    c.close()


@pytest.fixture(scope="session")
def c2():
    c = connect(DC2)
    yield c
    c.close()


@pytest.fixture(scope="session", autouse=True)
def daemons_ready():
    def ready():
        for h in ALL_DAEMONS:
            st = daemon_stats(h)
            if not all(p["connected"] and not p["recovering"] for p in st["peers"]):
                return False
        return True
    wait_until(ready, timeout=60, msg="both aerospike-ce-xdr connected")
    yield


@pytest.fixture
def set_name(request):
    # A fresh set per test keeps tests independent.
    return "t_" + request.node.name[:40].replace("[", "_").replace("]", "") + \
        "_" + uuid.uuid4().hex[:6]


@pytest.fixture
def paused():
    """Pause both directions (simulated WAN partition); always resume."""
    def pause(on=True, hosts=tuple(ALL_DAEMONS)):
        for h in hosts:
            daemon_pause(h, on)
    yield pause
    for h in ALL_DAEMONS:
        daemon_pause(h, False)


@pytest.fixture(scope="session")
def docker_client():
    import docker
    return docker.from_env()


def key_send():
    return {"key": aerospike.POLICY_KEY_SEND}
