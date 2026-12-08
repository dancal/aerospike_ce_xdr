"""Network fault injection between the two DCs (inter-daemon traffic only).

Rules are installed inside a node's network namespace (shared with its aerospike-ce-xdr
sidecar) via a throw-away aerospike-ce-xdr-nettools container with NET_ADMIN, so nothing
on the host and no client traffic is affected:

  * partition(): iptables DROP (blackhole, not reject) of everything to/from
    the other DC node - TCP connections hang exactly like a real WAN outage.
  * set_rtt(ms): tc netem delay on egress towards the other DC only (prio
    qdisc + u32 filter), half the RTT on each side.
"""

import docker

NETTOOLS = "aerospike-ce-xdr-nettools:latest"
NETWORK = "aerospike-ce-xdr-net"
CHAIN = "CE_XDR_FAULT"


class NetFault:
    def __init__(self, client=None, prefix="aerospike-ce-xdr"):
        self.client = client or docker.from_env()
        self.prefix = prefix

    def _node(self, dc):
        return f"{self.prefix}-server-{dc}"

    def ip(self, dc):
        c = self.client.containers.get(self._node(dc))
        return c.attrs["NetworkSettings"]["Networks"][NETWORK]["IPAddress"]

    def _sh(self, dc, script):
        return self.client.containers.run(
            NETTOOLS, ["sh", "-c", script], remove=True,
            network_mode=f"container:{self._node(dc)}", cap_add=["NET_ADMIN"])

    @staticmethod
    def _other(dc):
        return "dc2" if dc == "dc1" else "dc1"

    def partition(self):
        for dc in ("dc1", "dc2"):
            peer = self.ip(self._other(dc))
            self._sh(dc, f"""
                iptables -N {CHAIN} 2>/dev/null || iptables -F {CHAIN}
                iptables -C INPUT -j {CHAIN} 2>/dev/null || iptables -I INPUT -j {CHAIN}
                iptables -C OUTPUT -j {CHAIN} 2>/dev/null || iptables -I OUTPUT -j {CHAIN}
                iptables -A {CHAIN} -s {peer} -j DROP
                iptables -A {CHAIN} -d {peer} -j DROP
            """)

    def heal(self):
        for dc in ("dc1", "dc2"):
            self._sh(dc, f"iptables -F {CHAIN} 2>/dev/null || true")

    def set_rtt(self, rtt_ms, loss_pct=0.0, rate_mbit=0):
        """netem towards the other DC: RTT (half each way), optional packet
        loss and bandwidth cap per direction (a trans-oceanic link)."""
        one_way = rtt_ms / 2.0
        extra = (f" loss {loss_pct}%" if loss_pct else "") + \
            (f" rate {rate_mbit}mbit" if rate_mbit else "")
        for dc in ("dc1", "dc2"):
            peer = self.ip(self._other(dc))
            self._sh(dc, f"""
                tc qdisc del dev eth0 root 2>/dev/null || true
                tc qdisc add dev eth0 root handle 1: prio
                tc qdisc add dev eth0 parent 1:3 handle 30: netem delay {one_way}ms{extra}
                tc filter add dev eth0 protocol ip parent 1:0 prio 3 u32 match ip dst {peer}/32 flowid 1:3
            """)

    def clear_rtt(self):
        for dc in ("dc1", "dc2"):
            self._sh(dc, "tc qdisc del dev eth0 root 2>/dev/null || true")

    def clear_all(self):
        self.heal()
        self.clear_rtt()
