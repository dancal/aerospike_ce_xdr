"""Memory of the bed's processes, exactly.

Daemon: /proc/1/smaps_rollup inside its container (VmRSS in /proc/status is
kept per CPU and can be tens of MB off on a many-core host), open file
descriptors, threads. Server: jemalloc's bytes in use (heap_allocated_kbytes).
"""

from conftest import CLUSTER_NODES, NS, PREFIX


def nodes(dc=None):
    dcs = [dc] if dc else ["dc1", "dc2"]
    if CLUSTER_NODES:
        return [f"{d}-n{i}" for d in dcs for i in range(1, CLUSTER_NODES + 1)]
    return dcs


def daemon_mem(docker_client, node):
    """{"rss": kB, "anon": kB, "fds": n, "threads": n} of the daemon beside `node`."""
    c = docker_client.containers.get(f"{PREFIX}-daemon-{node}")
    rc, out = c.exec_run(["sh", "-c", "cat /proc/1/smaps_rollup; "
                          "echo Fds: $(ls /proc/1/fd | wc -l); "
                          "echo Threads: $(ls /proc/1/task | wc -l)"])
    assert rc == 0, out
    got = {}
    for line in out.decode().splitlines():
        name, _, rest = line.partition(":")
        if name in ("Rss", "Anonymous", "Fds", "Threads"):
            got[name] = int(rest.split()[0])
    return {"rss": got["Rss"], "anon": got["Anonymous"], "fds": got["Fds"],
            "threads": got["Threads"]}


def info_sum(client, name, context="statistics"):
    """A statistic summed over the DC's nodes. A name the servers do not have
    is an error - read as 0 it would satisfy every "nothing left" check."""
    total, seen = 0, False
    for _, (err, resp) in client.info_all(context).items():
        assert err is None, err
        for kv in resp.strip().split(";"):
            k, _, v = kv.partition("=")
            if k == name:
                total += int(v)
                seen = True
    assert seen, f"the servers have no statistic {name!r} in {context!r}"
    return total


def ns_stat(client, name):
    return info_sum(client, name, f"namespace/{NS}")


def set_objects(client, set_name):
    """Records of a set, in master copies (the per-node counts include every
    replica, so they are divided by the replication factor)."""
    total = 0
    for _, (err, resp) in client.info_all(f"sets/{NS}/{set_name}").items():
        assert err is None, err
        for kv in resp.strip().replace(";", ":").split(":"):
            k, _, v = kv.partition("=")
            if k == "objects":
                total += int(v)
    n = len(client.get_nodes())
    rf = ns_stat(client, "effective_replication_factor") // n
    return total / rf


def server_heap(client):
    """kB in use on the server heap, summed over the DC's nodes."""
    return info_sum(client, "heap_allocated_kbytes")
