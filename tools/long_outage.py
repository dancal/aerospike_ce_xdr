#!/usr/bin/env python3
"""Long WAN outage test, time-compressed.

What a 60+ minute outage does to replication depends on how much changed
and on what expired meanwhile, not on wall-clock time as such (nothing in
the daemon or server times out after an hour; the first real time limit is
xdr-bin-tombstone-ttl, 24 h). So the test cuts the DCs off for a few minutes
(real iptables blackhole) while pushing an hour's worth of changes, with TTLs
scaled to the outage so records really expire during it. run_performance.sh
also shrinks the change ring so the outage overflows it - as any hour-long
outage at production rates would - which exercises the scan catch-up path.

While the DCs are cut off both keep taking a mixed workload: updates (some
TTL-extending), record deletes, bin deletes, touches, counter increments and
short-TTL records that expire during the outage. Every 30 s it records the
daemons' lag and both namespaces' object / tombstone / memory counts.
After healing it measures reconnect and convergence time, verifies the DCs
are identical (count + checksum of every record, TTL spot check), reports
counter increments lost to last-writer-wins, and waits for the outage's
tombstones to be collected.

Run via:  ./run_performance.sh --long-outage 4
"""

import argparse
import csv
import datetime as dt
import json
import multiprocessing as mp
import os
import random
import sys
import time
import uuid

import aerospike

sys.path.insert(0, "/tools")
sys.path.insert(0, "/tests")
from netfault import NetFault  # noqa: E402
from perf import (NS, client, daemon_stats, log, snapshot,  # noqa: E402
                  wait_connected)

N_COUNTERS = 20


def ns_stats(dc):
    c = client(dc)
    try:
        raw = list(c.info_all(f"namespace/{NS}").values())[0][1]
    finally:
        c.close()
    kv = dict(x.split("=", 1) for x in raw.strip().split(";") if "=" in x)
    return {k: int(kv[k]) for k in ("objects", "tombstones", "index_used_bytes",
                                    "data_used_bytes", "expired_objects")}


# ------------------------------------------------------------------------------
# Workload.
#

def _worker(dc, set_name, n_keys, rate, deadline, seed, short_ttl, q):
    c = client(dc)
    rnd = random.Random(seed)
    counts = {}
    incs = [0] * N_COUNTERS
    interval = 1.0 / rate
    nxt = time.time()
    new_id = 0
    while time.time() < deadline:
        r = rnd.random()
        k = (NS, set_name, rnd.randrange(n_keys))
        op = None
        try:
            if r < 0.40:
                op = "update"
                c.put(k, {rnd.choice("abcde"): rnd.randrange(10**9), "dc": dc},
                      meta={"ttl": aerospike.TTL_DONT_UPDATE})
            elif r < 0.55:
                op = "update_ttl"  # extends TTL
                c.put(k, {rnd.choice("abcde"): rnd.randrange(10**9)},
                      meta={"ttl": 7200})
            elif r < 0.65:
                op = "delete"
                c.remove(k)
            elif r < 0.72:
                op = "bin_delete"
                c.put(k, {rnd.choice("abcde"): aerospike.null()},
                      meta={"ttl": aerospike.TTL_DONT_UPDATE})
            elif r < 0.78:
                op = "touch"
                c.touch(k, 7200)
            elif r < 0.88:
                op = "counter"
                i = rnd.randrange(N_COUNTERS)
                c.increment((NS, set_name, f"counter-{i}"), "n", 1)
                incs[i] += 1
            else:
                op = "short_ttl_create"  # expires during the outage
                new_id += 1
                c.put((NS, set_name, f"{dc}-{seed}-short-{new_id}"), {"s": new_id},
                      meta={"ttl": rnd.randrange(*short_ttl)})
            counts[op] = counts.get(op, 0) + 1
        except (aerospike.exception.RecordNotFound, aerospike.exception.BinNotFound):
            counts[op + "_notfound"] = counts.get(op + "_notfound", 0) + 1
        except Exception as e:
            counts["error"] = counts.get("error", 0) + 1
            counts["last_error"] = repr(e)[:200]
        nxt += interval
        d = nxt - time.time()
        if d > 0:
            time.sleep(d)
    c.close()
    q.put((dc, counts, incs))


def seed(set_name, n_keys, outage_s):
    log(f"seeding {n_keys} records + {N_COUNTERS} counters")
    c1, c2 = client("dc1"), client("dc2")
    rnd = random.Random(7)
    for i in range(n_keys):
        c = c1 if i % 2 else c2
        # Some expire mid-outage (and are updated meanwhile on the other DC).
        ttl = rnd.choice([0, 0, 0, int(outage_s * 0.4), int(outage_s * 0.8)])
        c.put((NS, set_name, i), {"a": i, "b": i, "c": i}, meta={"ttl": ttl})
    for i in range(N_COUNTERS):
        c1.put((NS, set_name, f"counter-{i}"), {"n": 0})
    c1.close()
    c2.close()


def wait_converged(set_name, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        s = snapshot(set_name)
        if s["dc1"] == s["dc2"]:
            return time.time() - t0, s["dc1"][0]
        time.sleep(2)
    return None, snapshot(set_name)


def ttl_spot_check(set_name, n_keys, n=2000):
    c1, c2 = client("dc1"), client("dc2")
    rnd = random.Random(11)
    checked = mismatched = 0
    examples = []
    for _ in range(n):
        k = (NS, set_name, rnd.randrange(n_keys))
        try:
            t1 = c1.get(k)[1]["ttl"]
            t2 = c2.get(k)[1]["ttl"]
        except aerospike.exception.RecordNotFound:
            continue
        checked += 1
        if abs(int(t1) - int(t2)) > 120:
            mismatched += 1
            if len(examples) < 5:
                examples.append((k[2], t1, t2))
    c1.close()
    c2.close()
    return {"checked": checked, "ttl_mismatch_over_120s": mismatched,
            "examples": examples}


def counters(set_name, incs):
    c1, c2 = client("dc1"), client("dc2")
    out = []
    for i in range(N_COUNTERS):
        k = (NS, set_name, f"counter-{i}")
        v1 = c1.get(k)[2].get("n")
        v2 = c2.get(k)[2].get("n")
        exp = incs["dc1"][i] + incs["dc2"][i]
        out.append({"key": i, "dc1": v1, "dc2": v2, "inc_dc1": incs["dc1"][i],
                    "inc_dc2": incs["dc2"][i], "lost": exp - min(v1, v2)})
    c1.close()
    c2.close()
    return out


def sample(rows, t0, phase):
    row = {"t_min": round((time.time() - t0) / 60, 2), "phase": phase}
    for dc in ("dc1", "dc2"):
        try:
            p = daemon_stats(dc)["peers"][0]
            row[f"{dc}_connected"] = int(p["connected"])
            row[f"{dc}_lag_s"] = round(p["lag_ms"] / 1000)
            row[f"{dc}_ring_gaps"] = p["ring_gaps"]
            row[f"{dc}_scan_catchups"] = p["scan_catchups"]
        except Exception:
            pass
        try:
            st = ns_stats(dc)
            for k, v in st.items():
                row[f"{dc}_{k}"] = v
        except Exception:
            pass
    rows.append(row)
    return row


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--outage-min", type=float, default=4)
    ap.add_argument("--rate", type=int, default=1500, help="ops/s per worker")
    ap.add_argument("--workers", type=int, default=4, help="worker processes per DC")
    ap.add_argument("--keys", type=int, default=100000)
    ap.add_argument("--results", default="/results")
    ap.add_argument("--stamp", default="")
    args = ap.parse_args()

    stamp = args.stamp or dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    outdir = os.path.join(args.results, f"long-outage-{stamp}")
    os.makedirs(outdir, exist_ok=True)
    set_name = "lo_" + uuid.uuid4().hex[:6]
    nf = NetFault()
    nf.clear_all()
    if wait_connected(60) is None:
        log("daemons not connected - abort")
        return 2

    outage_s = args.outage_min * 60
    seed(set_name, args.keys, outage_s)
    t, n = wait_converged(set_name, 300)
    log(f"seed converged ({n} records)")
    rows = []
    t0 = time.time()
    base = sample(rows, t0, "before")

    log(f"BLACKHOLE for {args.outage_min} min, {args.workers}x{args.rate} ops/s "
        "per DC mixed workload")
    nf.partition()
    t_cut = time.time()
    q = mp.Queue()
    short_ttl = (max(5, int(outage_s * 0.05)), max(10, int(outage_s * 0.8)))
    procs = [mp.Process(target=_worker, args=(dc, set_name, args.keys, args.rate,
                                               t_cut + outage_s, s, short_ttl, q))
             for dc in ("dc1", "dc2")
             for s in range(args.workers * (dc == "dc2"),
                            args.workers * (1 + (dc == "dc2")))]
    [p.start() for p in procs]
    healed = False
    try:
        last_print = 0
        while any(p.is_alive() for p in procs):
            row = sample(rows, t0, "outage")
            if time.time() - last_print > 300:
                log("outage " + json.dumps(row))
                last_print = time.time()
            time.sleep(30)
        res = {"dc1": ({}, [0] * N_COUNTERS), "dc2": ({}, [0] * N_COUNTERS)}
        for _ in procs:
            dc, counts, incs = q.get()
            for k, v in counts.items():
                res[dc][0][k] = v if isinstance(v, str) else res[dc][0].get(k, 0) + v
            res[dc] = (res[dc][0], [a + b for a, b in zip(res[dc][1], incs)])
        [p.join() for p in procs]
        peak = sample(rows, t0, "outage_end")
        nf.heal()
        healed = True
    finally:
        if not healed:
            nf.heal()
    t_heal = time.time()
    log("HEALED - waiting for reconnect and convergence")
    reconnect = wait_connected(600, idle=False)
    conv_s, n_live = wait_converged(set_name, 3600)
    sample(rows, t0, "converged")
    log(f"reconnect {reconnect:.1f}s, converged {conv_s}s after heal ({n_live} records)")

    ttl = ttl_spot_check(set_name, args.keys)
    ctr = counters(set_name, {dc: res[dc][1] for dc in res})

    # Tombstones from the outage are collected once the safe point moves past
    # them (both LSTs) and the tomb raider runs.
    t_gc0 = time.time()
    gc_s = None
    while time.time() - t_gc0 < 600:
        s1, s2 = ns_stats("dc1"), ns_stats("dc2")
        if s1["tombstones"] <= base["dc1_tombstones"] + 50 and \
                s2["tombstones"] <= base["dc2_tombstones"] + 50:
            gc_s = time.time() - t_gc0
            break
        time.sleep(5)
    after = sample(rows, t0, "after_gc")

    summary = {
        "outage_min": args.outage_min, "rate_per_dc": args.rate * args.workers,
        "keys": args.keys,
        "ops": {dc: res[dc][0] for dc in res},
        "ops_total": {dc: sum(v for k, v in res[dc][0].items() if isinstance(v, int))
                      for dc in res},
        "equiv_60min_rate_per_dc": round(
            sum(v for k, v in res["dc1"][0].items() if isinstance(v, int)) / 3600),
        "expired_during_outage": {dc: peak[f"{dc}_expired_objects"] -
                                  base[f"{dc}_expired_objects"] for dc in ("dc1", "dc2")},
        "lag_at_heal_s": {dc: peak.get(f"{dc}_lag_s") for dc in ("dc1", "dc2")},
        "tombstones": {"before": {dc: base[f"{dc}_tombstones"] for dc in ("dc1", "dc2")},
                       "at_heal": {dc: peak[f"{dc}_tombstones"] for dc in ("dc1", "dc2")},
                       "after_gc": {dc: after[f"{dc}_tombstones"] for dc in ("dc1", "dc2")}},
        "index_used_mb": {"before": {dc: round(base[f"{dc}_index_used_bytes"] / 2**20, 1) for dc in ("dc1", "dc2")},
                          "at_heal": {dc: round(peak[f"{dc}_index_used_bytes"] / 2**20, 1) for dc in ("dc1", "dc2")},
                          "after_gc": {dc: round(after[f"{dc}_index_used_bytes"] / 2**20, 1) for dc in ("dc1", "dc2")}},
        "data_used_mb": {"before": {dc: round(base[f"{dc}_data_used_bytes"] / 2**20, 1) for dc in ("dc1", "dc2")},
                         "at_heal": {dc: round(peak[f"{dc}_data_used_bytes"] / 2**20, 1) for dc in ("dc1", "dc2")},
                         "after_gc": {dc: round(after[f"{dc}_data_used_bytes"] / 2**20, 1) for dc in ("dc1", "dc2")}},
        "ring_gaps": {dc: after.get(f"{dc}_ring_gaps") for dc in ("dc1", "dc2")},
        "scan_catchups": {dc: after.get(f"{dc}_scan_catchups") for dc in ("dc1", "dc2")},
        "reconnect_after_heal_s": round(reconnect, 1) if reconnect else None,
        "converged": conv_s is not None,
        "converge_after_heal_s": round(conv_s, 1) if conv_s is not None else None,
        "records_after": n_live,
        "ttl_spot_check": ttl,
        "tombstone_gc_after_converge_s": round(gc_s, 1) if gc_s is not None else None,
        "counters": {"total_inc_dc1": sum(c["inc_dc1"] for c in ctr),
                     "total_inc_dc2": sum(c["inc_dc2"] for c in ctr),
                     "total_lost": sum(c["lost"] for c in ctr),
                     "detail": ctr},
    }
    with open(os.path.join(outdir, "summary.json"), "w") as f:
        json.dump(summary, f, indent=2)
    with open(os.path.join(outdir, "timeseries.csv"), "w", newline="") as f:
        keys = []
        for r in rows:
            keys += [k for k in r if k not in keys]
        w = csv.DictWriter(f, fieldnames=keys)
        w.writeheader()
        w.writerows(rows)
    s = dict(summary)
    s["counters"] = {k: v for k, v in summary["counters"].items() if k != "detail"}
    log("SUMMARY " + json.dumps(s, indent=1))
    log(f"results: {outdir}")

    for dc in ("dc1", "dc2"):
        c = client(dc)
        c.truncate(NS, set_name, 0)
        c.close()
    return 0 if summary["converged"] and ttl["ttl_mismatch_over_120s"] == 0 else 1


if __name__ == "__main__":
    mp.set_start_method("fork")
    sys.exit(main())
