"""WAN link: TLS 1.3 with pre-shared keys (single-node bed) or certificates
(cluster bed), compression, delta shipping (+ need-full), direct apply on
partition masters.

Needs the test-bed secrets (tools/gen_test_keys.sh -> config/tls, mounted at
/tls).
"""

import hashlib
import os
import socket
import ssl
import struct
import time

import pytest

from conftest import (CLUSTER_NODES, DAEMON_PORT, NS, daemon_hosts, daemon_stats,
                      get_bins, wait_until)

TLS = os.environ.get("TLS_DIR", "/tls")
F_HELLO, F_HELLO_ACK, F_STATS = 1, 2, 7

pytestmark = pytest.mark.skipif(not os.path.exists(f"{TLS}/ca.crt"),
                                reason="no test-bed secrets")


def peer_sum(dc, field):
    return sum(p[field] for h in daemon_hosts(dc) for p in daemon_stats(h)["peers"])


def inbound_sum(dc, field):
    return sum(daemon_stats(h)["inbound"][field] for h in daemon_hosts(dc))


def frame(ftype, payload=b""):
    return struct.pack("<IB", len(payload) + 1, ftype) + payload


def hello(dc, src, version=3, features=0):
    s16 = lambda s: struct.pack("<H", len(s)) + s.encode()  # noqa: E731
    return frame(F_HELLO, struct.pack("<BB", version, src) + s16(dc) + s16(NS) +
                 struct.pack("<Q", 0xC0FFEE) + bytes([features]))


def read_frame(s):
    hdr = b""
    while len(hdr) < 5:
        c = s.recv(5 - len(hdr))
        if not c:
            return None
        hdr += c
    ln, t = struct.unpack("<IB", hdr)
    body = b""
    while len(body) < ln - 1:
        c = s.recv(ln - 1 - len(body))
        if not c:
            return None
        body += c
    return t, body


def tls_conn(host, cert, ca="ca.crt", server_name="dc1"):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    ctx.load_verify_locations(f"{TLS}/{ca}")
    ctx.load_cert_chain(f"{TLS}/{cert}.crt", f"{TLS}/{cert}.key")
    raw = socket.create_connection((host, DAEMON_PORT), timeout=5)
    return ctx.wrap_socket(raw, server_hostname=server_name)


def refused(fn):
    """True if the daemon closed / failed the connection instead of answering."""
    try:
        return fn() is None
    except (ssl.SSLError, ConnectionError, OSError):
        return True


DC1 = daemon_hosts("dc1")[0]


def link_mode():
    st = daemon_stats(DC1)["link"]
    return "psk" if st["psk"] else "cert" if st["certs"] else "none"


psk_only = pytest.mark.skipif("link_mode() != 'psk'", reason="pre-shared key bed only")
cert_only = pytest.mark.skipif("link_mode() != 'cert'", reason="certificate bed only")


def read_key(name):
    with open(f"{TLS}/{name}.key") as f:
        return bytes.fromhex("".join(f.read().split()))


def key_id(key):
    return hashlib.sha256(b"aerospike-ce-xdr psk id v1" + key).digest()[:8].hex()


def psk_conn(host, identity, key):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE  # the key authenticates the server
    ctx.set_psk_client_callback(lambda hint: (identity, key))
    raw = socket.create_connection((host, DAEMON_PORT), timeout=5)
    return ctx.wrap_socket(raw)


def test_links_are_tls_compressed_multi_stream():
    mode = link_mode()
    assert mode in ("psk", "cert")
    for dc in ("dc1", "dc2"):
        for h in daemon_hosts(dc):
            st = daemon_stats(h)
            assert st["link"]["tls"] is True
            for p in st["peers"]:
                assert p["connected"] and p["tls"] and p["zstd"], p
                assert p["auth"] == mode, p
                assert p["streams"] == 2, p


def test_every_stream_carries_heartbeats():
    # An idle link: the receiver drops a stream it hears nothing on, so the
    # heartbeat goes over each of them (every 500 ms on the test bed).
    time.sleep(3)
    for dc in ("dc1", "dc2"):
        for h in daemon_hosts(dc):
            inb = daemon_stats(h)["inbound"]
            assert inb["max_idle_ms"] < 2500, (h, inb)
    assert inbound_sum("dc1", "active") >= 2 and inbound_sum("dc2", "active") >= 2


def authenticated_conn():
    """A link the daemon accepts (this bed's key / certificate) - no hello yet."""
    if link_mode() == "psk":
        key = read_key("dc1-dc2")
        return psk_conn(DC1, "dc2." + key_id(key), key)
    return tls_conn(DC1, "dc2")


def test_oversized_frame_before_hello_refused():
    # Before the other end has said who it is, a frame is 64 KiB at most:
    # the connection is closed on the header, nothing is read or buffered.
    with authenticated_conn() as s:
        s.sendall(struct.pack("<IB", 64 << 20, F_HELLO) + b"x" * 1024)
        s.settimeout(5)
        assert refused(lambda: s.recv(1) or None)
    # ... while the same link is fine with a proper hello.
    with authenticated_conn() as s:
        s.sendall(hello("dc2", 2))
        assert read_frame(s)[0] == F_HELLO_ACK


def test_silent_connection_is_dropped():
    # A connection that never says hello does not hold its thread: closed
    # after the peer timeout (10 s on the test bed).
    with authenticated_conn() as s:
        s.settimeout(20)
        t0 = time.time()
        assert refused(lambda: s.recv(1) or None)
        assert time.time() - t0 < 15


def test_plaintext_to_peer_port_refused():
    before = inbound_sum("dc1", "rejected_tls")

    def plain():
        with socket.create_connection((DC1, DAEMON_PORT), timeout=5) as s:
            s.sendall(frame(F_STATS))
            return read_frame(s)

    assert refused(plain)
    wait_until(lambda: inbound_sum("dc1", "rejected_tls") > before,
               msg="rejected_tls counted")


@cert_only
def test_certificate_from_unknown_ca_refused():
    def rogue():
        with tls_conn(DC1, "rogue-dc1", server_name="dc1") as s:
            s.sendall(hello("dc2", 2))
            return read_frame(s)

    assert refused(rogue)


@cert_only
def test_server_certificate_is_verified():
    # Our client side: the daemon's certificate must chain to the CA and
    # carry its DC name - a wrong expected name fails the handshake.
    with pytest.raises(ssl.SSLCertVerificationError):
        tls_conn(DC1, "dc2", server_name="not-dc1").close()


@cert_only
def test_certificate_must_match_claimed_dc():
    # A valid certificate for dc1 cannot pose as dc2.
    def impostor():
        with tls_conn(DC1, "dc1") as s:
            s.sendall(hello("dc2", 2))
            return read_frame(s)

    assert refused(impostor)


@cert_only
def test_unknown_dc_refused():
    def unknown():
        with tls_conn(DC1, "dc2") as s:
            s.sendall(hello("dc9", 9))
            return read_frame(s)

    assert refused(unknown)


@cert_only
def test_valid_peer_handshake():
    with tls_conn(DC1, "dc2") as s:
        assert s.version() == "TLSv1.3"
        s.sendall(hello("dc2", 2))
        t, body = read_frame(s)
        assert t == F_HELLO_ACK
        assert body[0] == 1  # dc1's src-id


def psk_hello(identity, key, dc="dc2", src=2):
    with psk_conn(DC1, identity, key) as s:
        s.sendall(hello(dc, src))
        return read_frame(s)


@psk_only
def test_psk_valid_handshake():
    key = read_key("dc1-dc2")
    with psk_conn(DC1, "dc2." + key_id(key), key) as s:
        assert s.version() == "TLSv1.3"
        s.sendall(hello("dc2", 2))
        t, body = read_frame(s)
        assert t == F_HELLO_ACK
        assert body[0] == 1  # dc1's src-id


@psk_only
def test_psk_rotation_key_accepted():
    # The second key of 'peer-key' is accepted too - rotate without downtime.
    key = read_key("dc1-dc2.next")
    t, _ = psk_hello("dc2." + key_id(key), key)
    assert t == F_HELLO_ACK


@psk_only
def test_psk_wrong_key_refused():
    before = inbound_sum("dc1", "rejected_tls")
    good, bad = read_key("dc1-dc2"), os.urandom(32)
    # Known identity, wrong key (binder check fails) / unknown identity.
    assert refused(lambda: psk_hello("dc2." + key_id(good), bad))
    assert refused(lambda: psk_hello("dc2." + key_id(bad), bad))
    wait_until(lambda: inbound_sum("dc1", "rejected_tls") >= before + 2,
               msg="rejected_tls counted")


@psk_only
def test_psk_key_bound_to_dc():
    # The dc1-dc2 key cannot be presented under another DC's name, nor used
    # for a HELLO claiming another DC.
    key = read_key("dc1-dc2")
    assert refused(lambda: psk_hello("dc9." + key_id(key), key, dc="dc9", src=9))
    assert refused(lambda: psk_hello("dc2." + key_id(key), key, dc="dc9", src=9))


@psk_only
def test_certificate_client_refused_on_psk_link():
    def cert_client():
        with tls_conn(DC1, "dc2") as s:
            s.sendall(hello("dc2", 2))
            return read_frame(s)

    assert refused(cert_client)


def test_delta_ships_only_changed_bins(c1, c2, set_name):
    k = (NS, set_name, "wide")
    wide = {f"b{i}": "x" * 200 + str(i) for i in range(20)}
    c1.put(k, wide)
    wait_until(lambda: get_bins(c2, k) == wide)

    bins0 = peer_sum("dc1", "bins_shipped")
    delta0 = peer_sum("dc1", "delta_records")
    n = 30
    for i in range(n):
        c1.put(k, {"b0": i})
        wait_until(lambda: (get_bins(c2, k) or {}).get("b0") == i, interval=0.02)

    want = dict(wide, b0=n - 1)
    assert get_bins(c2, k) == want
    shipped = peer_sum("dc1", "bins_shipped") - bins0
    # Full records would be 20 bins per update.
    assert shipped <= 2 * n, shipped
    assert peer_sum("dc1", "delta_records") - delta0 >= n // 2


def test_delta_to_absent_record_is_reshipped_full(c1, c2, set_name, paused):
    # The record expires in DC1 during an outage while DC2 changes one bin:
    # DC2 ships a delta, DC1 has no record and asks for the full state.
    k = (NS, set_name, "need-full")
    c1.put(k, {"a": 1, "b": 1}, meta={"ttl": 5})
    wait_until(lambda: get_bins(c2, k) == {"a": 1, "b": 1})
    nf0 = peer_sum("dc2", "need_full")
    paused(True)
    c2.put(k, {"b": 2}, meta={"ttl": 3600})
    wait_until(lambda: get_bins(c1, k) is None, timeout=30, interval=0.5,
               msg="expired on DC1")
    paused(False)
    wait_until(lambda: get_bins(c1, k) == {"a": 1, "b": 2}, timeout=30,
               msg="full record restored on DC1")
    assert peer_sum("dc2", "need_full") > nf0


def test_compression_saves_bytes(c1, c2, set_name):
    raw0, wire0 = peer_sum("dc1", "raw_bytes_out"), peer_sum("dc1", "wire_bytes_out")
    for i in range(300):
        c1.put((NS, set_name, f"z{i}"), {"name": "customer-profile", "city": "Seoul",
                                         "note": "lorem ipsum " * 20, "n": i})
    wait_until(lambda: get_bins(c2, (NS, set_name, "z299")) is not None)
    raw = peer_sum("dc1", "raw_bytes_out") - raw0
    wire = peer_sum("dc1", "wire_bytes_out") - wire0
    assert raw > 0 and wire * 3 < raw, (raw, wire)


def test_partition_map_known():
    for h in daemon_hosts("dc2"):
        assert daemon_stats(h)["link"]["router_mapped"] == 4096


@pytest.mark.skipif(not CLUSTER_NODES, reason="cluster test bed only")
def test_apply_direct_on_masters(c1, c2, set_name):
    d0 = inbound_sum("dc2", "direct")
    for i in range(300):
        c1.put((NS, set_name, f"d{i}"), {"v": i})
    wait_until(lambda: all(get_bins(c2, (NS, set_name, f"d{i}")) == {"v": i}
                           for i in range(0, 300, 30)))
    wait_until(lambda: inbound_sum("dc2", "direct") - d0 >= 100,
               msg="records applied on their masters")
