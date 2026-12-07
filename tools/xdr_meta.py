#!/usr/bin/env python3
"""Dump CE XDR per-bin metadata (READ_META type-5 command) of one record.

Must run in the node's network namespace (loopback only), e.g.
  docker run --rm --network container:aerospike-ce-xdr-server-dc1 -v $PWD/tools:/t \
      aerospike-ce-xdr-tests:latest python /t/xdr_meta.py test <set> <key>
"""
import socket
import struct
import sys

import aerospike


def build_msg(ns, payload):
    fields = b""
    for ftype, data in ((0, ns.encode()), (250, payload)):
        fields += struct.pack(">IB", len(data) + 1, ftype) + data
    hdr = struct.pack(">BBBBBBIIIHH", 22, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0)
    body = hdr + fields
    return struct.pack(">Q", (2 << 56) | (5 << 48) | len(body)) + body


def recv(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise ConnectionError
        b += c
    return b


def control(ns, payload, host="127.0.0.1", port=3000):
    with socket.create_connection((host, port)) as s:
        s.sendall(build_msg(ns, payload))
        (h,) = struct.unpack(">Q", recv(s, 8))
        return recv(s, h & 0xFFFFFFFFFFFF)


def read_meta(ns, digest):
    r = control(ns, bytes([2]) + struct.pack("<I", 1) + digest)
    p = 0
    status, n = r[0], struct.unpack_from("<I", r, 1)[0]
    p = 5 + 20
    found = r[p]; p += 1
    if found != 1:
        return {"found": found}
    lut, vt, gen, flags = struct.unpack_from("<QIHB", r, p); p += 15
    sl = r[p]; p += 1; st = r[p:p + sl].decode(); p += sl
    (kl,) = struct.unpack_from("<I", r, p); p += 4 + kl
    (nb,) = struct.unpack_from("<H", r, p); p += 2
    bins = []
    for _ in range(nb):
        nl = r[p]; p += 1; name = r[p:p + nl].decode(); p += nl
        blut, src, bflags, pt = struct.unpack_from("<QBBB", r, p); p += 11
        (vl,) = struct.unpack_from("<I", r, p); p += 4 + vl
        bins.append((name, blut, src, "TOMB" if bflags & 1 else "live", pt))
    return {"lut": lut, "void_time": vt, "gen": gen, "flags": flags, "set": st,
            "bins": bins}


def status(ns):
    r = control(ns, bytes([5]))
    keys = ["epoch", "next_seq", "lost_upto_lut", "n_overwritten"]
    vals = struct.unpack_from("<QQQQ", r, 1)
    out = dict(zip(keys, vals))
    out["src_id"] = r[33]
    out.update(dict(zip(["safe_lut", "n_tombstones", "n_raided", "now_ms"],
                        struct.unpack_from("<QQQQ", r, 34))))
    return out


if __name__ == "__main__":
    ns = sys.argv[1]
    if len(sys.argv) == 2:
        print(status(ns))
    else:
        key = sys.argv[3]
        key = int(key) if key.isdigit() else key
        d = aerospike.calc_digest(ns, sys.argv[2], key)
        print(read_meta(ns, bytes(d)))
