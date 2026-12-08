"""Workload and oracle as commands, for scenarios driven from the host where
the bed changes under the workload (tests/upgrade/*.sh):

    scenario.py run   --state F.pkl --stop-file F.stop [--seed N] [--set S] [--seconds T]
                      [--dcs dc1]
        write (chaos.Workload) until the stop file appears or T seconds pass,
        then save what both DCs must hold (the oracle) to F.pkl; --dcs: write
        at these DCs only
    scenario.py check --state F.pkl [--state G.pkl ...] [--timeout 180] [--only dc1]
        wait until the bed is ready and holds every oracle; --only: one DC
        without replication (its own keys and, with --snapshot, the rest)
    scenario.py ready [--timeout 240]
        wait until every daemon is connected and idle and the clusters are whole
    (check / ready --servers-only: ask the servers only - while daemons of
    another version run, whose STATS differ)
    scenario.py snapshot --state F.pkl --dc dc1 --out S.pkl
        save what a DC holds of the scenario's records (all of them, as read)
    scenario.py same --snapshot S.pkl --dc dc1 [--timeout T]
        the DC holds exactly what the snapshot says (within T seconds)
    scenario.py stat --dc dc1 --name tombstones [--expect 0] [--timeout T]
        a namespace statistic, summed over the DC's nodes

Exit status 0 / 1; violations are printed with the history of their keys.
"""

import argparse
import os
import pickle
import random
import sys
import time

from chaos import Workload, connect_dc, wait_bed_ready, wait_servers_ready
from conftest import NS


def _clients(dcs=("dc1", "dc2")):
    return {dc: connect_dc(dc) for dc in dcs}


def cmd_run(a):
    clients = _clients(tuple(a.dcs.split(",")))
    seed = a.seed or random.SystemRandom().randrange(1, 2 ** 31)
    wl = Workload(clients, a.set or f"sc{seed}", seed, own_keys=a.own_keys,
                  shared_keys=a.shared_keys, rate=a.rate).start()
    print(f"workload seed {seed} set {wl.set} running", flush=True)
    t0 = time.time()
    while not os.path.exists(a.stop_file) and (not a.seconds or time.time() - t0 < a.seconds):
        time.sleep(0.2)
    wl.stop()
    with open(a.state, "wb") as f:
        pickle.dump(wl.state(), f)
    print(f"workload stopped after {time.time() - t0:.0f} s: {wl.ops()} operations "
          f"{dict(wl.counts)}", flush=True)
    return 0


def _load(paths, clients):
    out = []
    for p in paths:
        with open(p, "rb") as f:
            out.append(Workload.from_state(clients, pickle.load(f)))
    return out


def cmd_check(a):
    if a.only:
        # One DC on its own: the keys it wrote hold what it wrote.
        clients = _clients((a.only,))
        rc = 0
        for wl in _load(a.state, clients):
            # Written at this DC alone: every key counts. Else its own keys.
            alone = set(wl.own_names) == {a.only}
            bad = [(n, w) for n, w in wl.check(clients)
                   if alone or w.startswith(f"own key of {a.only} ")]
            print(f"{wl.set}: {'every key' if alone else 'own keys'} of {a.only} - "
                  f"{'ok' if not bad else 'VIOLATED'}")
            if bad:
                print(wl.report(bad))
                rc = 1
        return rc

    clients = _clients()
    try:
        (wait_servers_ready if a.servers_only else wait_bed_ready)(clients, timeout=a.ready_timeout)
    except AssertionError as e:
        print(f"bed not ready: {e}")
        return 1
    rc = 0
    for wl in _load(a.state, clients):
        try:
            wl.converge(timeout=a.timeout)
            print(f"{wl.set}: oracle holds at both DCs ({wl.ops()} operations)")
        except AssertionError as e:
            print(f"{wl.set}: {e}")
            rc = 1
    return rc


def cmd_ready(a):
    clients = _clients()
    try:
        (wait_servers_ready if a.servers_only else wait_bed_ready)(clients, timeout=a.timeout)
    except AssertionError as e:
        print(f"bed not ready: {e}")
        return 1
    print("bed ready")
    return 0


def _records(client, wl):
    names = wl.shared_names + [n for dc in sorted(wl.own_names) for n in wl.own_names[dc]]
    return {n: Workload._read(client, (NS, wl.set, n)) for n in names}


def cmd_snapshot(a):
    clients = _clients((a.dc,))
    snap = {}
    for wl in _load(a.state, clients):
        snap[wl.set] = (wl.state(), _records(clients[a.dc], wl))
    with open(a.out, "wb") as f:
        pickle.dump(snap, f)
    print(f"snapshot of {a.dc}: " + ", ".join(
        f"{s} {sum(v is not None for v in recs.values())} records of {len(recs)} keys"
        for s, (_st, recs) in snap.items()))
    return 0


def cmd_same(a):
    clients = _clients((a.dc,))
    with open(a.snapshot, "rb") as f:
        snap = pickle.load(f)
    rc = 0
    deadline = time.time() + a.timeout
    for s, (st, want) in snap.items():
        wl = Workload.from_state(clients, st)
        while True:
            got = _records(clients[a.dc], wl)
            diff = [n for n in want if got[n] != want[n]]
            if not diff or time.time() > deadline:
                break
            time.sleep(1)
        live = sum(v is not None for v in want.values())
        print(f"{s} at {a.dc}: {live} records, {len(want) - live} deleted keys - "
              f"{'same as the snapshot' if not diff else f'{len(diff)} DIFFER'}")
        for n in diff[:10]:
            print(f"  {n}: has {str(got[n])[:80]}, snapshot {str(want[n])[:80]}")
        rc |= bool(diff)
    return rc


def cmd_stat(a):
    from memstat import ns_stat
    clients = _clients((a.dc,))
    deadline = time.time() + a.timeout
    while True:
        v = ns_stat(clients[a.dc], a.name)
        if a.expect is None or v == a.expect or time.time() > deadline:
            break
        time.sleep(1)
    print(f"{a.dc} {a.name} = {v}" + ("" if a.expect is None else f" (expected {a.expect})"))
    return 0 if a.expect is None or v == a.expect else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("run")
    p.add_argument("--state", required=True)
    p.add_argument("--stop-file", required=True)
    p.add_argument("--seed", type=int, default=0)
    p.add_argument("--set", default="")
    p.add_argument("--seconds", type=float, default=0)
    p.add_argument("--own-keys", type=int, default=300)
    p.add_argument("--shared-keys", type=int, default=200)
    p.add_argument("--rate", type=int, default=120)
    p.add_argument("--dcs", default="dc1,dc2")
    p = sub.add_parser("check")
    p.add_argument("--state", action="append", required=True)
    p.add_argument("--timeout", type=float, default=180)
    p.add_argument("--ready-timeout", type=float, default=240)
    p.add_argument("--only", default="")
    p.add_argument("--servers-only", action="store_true")
    p = sub.add_parser("ready")
    p.add_argument("--timeout", type=float, default=240)
    p.add_argument("--servers-only", action="store_true")
    p = sub.add_parser("snapshot")
    p.add_argument("--state", action="append", required=True)
    p.add_argument("--dc", required=True)
    p.add_argument("--out", required=True)
    p = sub.add_parser("same")
    p.add_argument("--snapshot", required=True)
    p.add_argument("--dc", required=True)
    p.add_argument("--timeout", type=float, default=0)
    p = sub.add_parser("stat")
    p.add_argument("--dc", required=True)
    p.add_argument("--name", required=True)
    p.add_argument("--expect", type=int, default=None)
    p.add_argument("--timeout", type=float, default=0)
    a = ap.parse_args()
    return {"run": cmd_run, "check": cmd_check, "ready": cmd_ready,
            "snapshot": cmd_snapshot, "same": cmd_same, "stat": cmd_stat}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
