#!/usr/bin/env python3
"""CE XDR performance / resilience benchmark (runs in the aerospike-ce-xdr-tests image).

Scenarios
  oneway     max-rate writes on DC1 only        -> throughput, DC1->DC2 lag, drain
  bidir      max-rate writes on both DCs, shared keyspace (conflicts)
  wan        oneway with simulated WAN RTT (--wan-rtt-ms) between the DCs
  ocean      both DCs at --ocean-rate over a trans-oceanic link: --ocean-rtt-ms
             RTT, --ocean-loss-pct loss, --ocean-mbit cap (tc netem)
  partition  both DCs write at --partition-rate during a real blackhole of
             --partition-sec, then heal -> reconnect & catch-up time
  partition_heavy  same at max rate - overflows the 1M-entry change ring, so
             catch-up goes through the LST recovery scan

Every scenario ends with a convergence check (record count + order-independent
checksum of every record on both DCs) and truncates its set.

Lag is measured with probes: a process writes time.time_ns() into a probe
record at the source every 20 ms, a process at the destination polls it every
1 ms (same host clock).
"""

import argparse
import csv
import datetime as dt
import hashlib
import json
import multiprocessing as mp
import os
import random
import socket
import statistics
import struct
import sys
import threading
import time
import uuid

import aerospike

sys.path.insert(0, "/tests")
from netfault import NetFault  # noqa: E402

NS = "test"
HOSTS = {"dc1": os.environ.get("DC1_HOST", "server-dc1"),
         "dc2": os.environ.get("DC2_HOST", "server-dc2")}
DAEMON_PORT = 3101  # admin-listen


# ------------------------------------------------------------------------------
# Helpers.
#

def client(dc):
    return aerospike.client({"hosts": [(HOSTS[dc], 3000)],
                             "policies": {"timeout": 10000},
                             "max_conns_per_node": 512}).connect()


def daemon_stats(dc):
    with socket.create_connection((HOSTS[dc], DAEMON_PORT), timeout=5) as s:
        s.sendall(struct.pack("<IB", 1, 7))
        hdr = b""
        while len(hdr) < 5:
            hdr += s.recv(5 - len(hdr))
        ln, _ = struct.unpack("<IB", hdr)
        body = b""
        while len(body) < ln - 1:
            body += s.recv(ln - 1 - len(body))
    (n,) = struct.unpack("<I", body[:4])
    return json.loads(body[4:4 + n])


def pct(samples, p):
    if not samples:
        return None
    s = sorted(samples)
    k = min(len(s) - 1, max(0, int(round(p / 100.0 * (len(s) - 1)))))
    return round(s[k], 1)


def log(msg):
    print(f"[{dt.datetime.now().strftime('%H:%M:%S')}] {msg}", flush=True)


# ------------------------------------------------------------------------------
# Load generator.
#

def _load_worker(dc, set_name, keyspace, value_size, deadline, rate, seed, q):
    c = client(dc)
    rnd = random.Random(seed)
    pad = "x" * value_size
    ops = errs = 0
    interval = 1.0 / rate if rate > 0 else 0.0
    nxt = time.time()
    while time.time() < deadline:
        k = (NS, set_name, rnd.randrange(keyspace))
        try:
            c.put(k, {"v": ops, "w": seed, "p": pad})
            ops += 1
        except Exception:
            errs += 1
        if interval:
            nxt += interval
            d = nxt - time.time()
            if d > 0:
                time.sleep(d)
    c.close()
    q.put((ops, errs))


def run_load(dcs, set_name, args, duration, rate_per_dc):
    q = mp.Queue()
    procs = []
    deadline = time.time() + duration
    for dc in dcs:
        for w in range(args.workers):
            r = rate_per_dc / args.workers if rate_per_dc else 0
            seed = (1 if dc == "dc1" else 2) * 100000 + w
            p = mp.Process(target=_load_worker, args=(
                dc, set_name, args.keyspace, args.value_size, deadline, r,
                seed, q))
            p.start()
            procs.append(p)
    return procs, q


def join_load(procs, q):
    ops = errs = 0
    for _ in procs:
        o, e = q.get()
        ops += o
        errs += e
    for p in procs:
        p.join()
    return ops, errs


# ------------------------------------------------------------------------------
# Lag probes.
#

def _probe_writer(src, probe_set, stop):
    # A NEW key per probe: an overwritten key would be shipped with its latest
    # value (the daemon reads current state), hiding the real lag.
    c = client(src)
    i = 0
    while not stop.is_set():
        try:
            c.put((NS, probe_set, f"{src}-{i}"), {"ts": time.time_ns()})
            i += 1
        except Exception:
            pass
        time.sleep(0.02)
    c.close()


def _probe_reader(src, dst, probe_set, stop, q):
    c = client(dst)
    i = 0
    lags = []
    while not stop.is_set():
        try:
            ts = c.get((NS, probe_set, f"{src}-{i}"))[2]["ts"]
            lags.append((time.time_ns() - ts) / 1e6)
            i += 1
            continue
        except aerospike.exception.RecordNotFound:
            pass
        except Exception:
            pass
        time.sleep(0.001)
    c.close()
    q.put((src, lags))


class Probes:
    def __init__(self, directions, probe_set):
        self.stop = mp.Event()
        self.q = mp.Queue()
        self.procs = []
        self.directions = directions
        for src, dst in directions:
            for target, a in ((_probe_writer, (src, probe_set, self.stop)),
                              (_probe_reader, (src, dst, probe_set, self.stop, self.q))):
                p = mp.Process(target=target, args=a)
                p.start()
                self.procs.append(p)

    def finish(self):
        self.stop.set()
        out = {}
        for _ in self.directions:
            src, lags = self.q.get()
            out[src] = lags
        for p in self.procs:
            p.join()
        return out


# ------------------------------------------------------------------------------
# Daemon stats sampler.
#

class Sampler(threading.Thread):
    def __init__(self, label):
        super().__init__(daemon=True)
        self.rows = []
        self.label = label
        self.stop = threading.Event()
        self.t0 = time.time()

    def run(self):
        while not self.stop.is_set():
            row = {"t": round(time.time() - self.t0, 2), "phase": self.label}
            for dc in ("dc1", "dc2"):
                try:
                    st = daemon_stats(dc)
                    p = st["peers"][0]
                    row[f"{dc}_connected"] = int(p["connected"])
                    row[f"{dc}_recovering"] = int(p["recovering"])
                    row[f"{dc}_shipped"] = p["records_shipped"]
                    row[f"{dc}_lst_lag_ms"] = p["lag_ms"]
                    row[f"{dc}_ring_gaps"] = p["ring_gaps"]
                    row[f"{dc}_recoveries"] = p["recoveries"]
                    row[f"{dc}_ring_overwritten"] = st["ring_overwritten"]
                    row[f"{dc}_tombstones"] = st["tombstones"]
                except Exception:
                    row[f"{dc}_connected"] = ""
            self.rows.append(row)
            self.stop.wait(1.0)

    def finish(self):
        self.stop.set()
        self.join()
        return self.rows


# ------------------------------------------------------------------------------
# Convergence check.
#

def _digest_scan(dc, set_name, q):
    c = client(dc)
    n = 0
    acc = 0
    for key, _, bins in c.query(NS, set_name).results():
        h = hashlib.blake2b(bytes(key[3]) + repr(sorted(bins.items())).encode(),
                            digest_size=8).digest()
        acc = (acc + int.from_bytes(h, "little")) & 0xFFFFFFFFFFFFFFFF
        n += 1
    c.close()
    q.put((dc, n, acc))


def snapshot(set_name):
    q = mp.Queue()
    ps = [mp.Process(target=_digest_scan, args=(dc, set_name, q)) for dc in ("dc1", "dc2")]
    [p.start() for p in ps]
    res = {}
    for _ in ps:
        dc, n, acc = q.get()
        res[dc] = (n, acc)
    [p.join() for p in ps]
    return res


def wait_converged(set_name, timeout):
    t0 = time.time()
    last = None
    while time.time() - t0 < timeout:
        s = snapshot(set_name)
        last = s
        if s["dc1"] == s["dc2"]:
            return True, time.time() - t0, s["dc1"][0]
        time.sleep(1.0)
    return False, time.time() - t0, last


def wait_fence(src, dst, set_name, timeout):
    """Write a fence record at src after the load; time until visible at dst."""
    cs, cd = client(src), client(dst)
    k = (NS, set_name, f"fence-{src}-{uuid.uuid4().hex[:6]}")
    cs.put(k, {"f": 1})
    t0 = time.time()
    try:
        while time.time() - t0 < timeout:
            try:
                cd.get(k)
                return time.time() - t0
            except aerospike.exception.RecordNotFound:
                time.sleep(0.01)
        return None
    finally:
        cs.close()
        cd.close()


def cleanup(set_name):
    for dc in ("dc1", "dc2"):
        c = client(dc)
        try:
            c.truncate(NS, set_name, 0)
        finally:
            c.close()


def wait_connected(timeout=120, idle=True):
    """Seconds until both links are up (and, with idle, not recovering)."""
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            ps = [daemon_stats(dc)["peers"][0] for dc in ("dc1", "dc2")]
            if all(p["connected"] and not (idle and p["recovering"]) for p in ps):
                return time.time() - t0
        except Exception:
            pass
        time.sleep(0.2)
    return None


# ------------------------------------------------------------------------------
# Scenarios.
#

def lag_summary(lags):
    return {"n": len(lags), "p50_ms": pct(lags, 50), "p95_ms": pct(lags, 95),
            "p99_ms": pct(lags, 99), "max_ms": round(max(lags), 1) if lags else None,
            "mean_ms": round(statistics.mean(lags), 1) if lags else None}


def scenario_load(name, args, writers, rtt_ms=0, rate_per_dc=0, loss_pct=0.0,
                  rate_mbit=0):
    nf = NetFault()
    run = uuid.uuid4().hex[:6]
    set_name, probe_set = f"perf_{name}_{run}", f"perfprobe_{name}_{run}"
    dirs = [("dc1", "dc2")] if writers == ["dc1"] else [("dc1", "dc2"), ("dc2", "dc1")]
    if rtt_ms:
        nf.set_rtt(rtt_ms, loss_pct, rate_mbit)
    before = {dc: daemon_stats(dc)["peers"][0] for dc in ("dc1", "dc2")}
    sampler = Sampler(name)
    sampler.start()
    try:
        probes = Probes(dirs, probe_set)
        time.sleep(1.0)
        log(f"{name}: load on {writers} for {args.duration}s, {args.workers} workers/DC, "
            + (f"{rate_per_dc}/s per DC" if rate_per_dc else "max rate")
            + (f", WAN RTT {rtt_ms} ms" if rtt_ms else "")
            + (f", loss {loss_pct}%" if loss_pct else "")
            + (f", {rate_mbit} Mbit/s" if rate_mbit else ""))
        procs, q = run_load(writers, set_name, args, args.duration, rate_per_dc)
        ops, errs = join_load(procs, q)
        t_end = time.time()
        drains = {}
        for src, dst in dirs:
            drains[src] = wait_fence(src, dst, set_name, args.timeout)
        drain = max(d for d in drains.values() if d is not None) if all(
            d is not None for d in drains.values()) else None
        lags = probes.finish()
        ok, t_conv, n = wait_converged(set_name, args.timeout)
        rows = sampler.finish()
    finally:
        if rtt_ms:
            nf.clear_rtt()
    after = {dc: daemon_stats(dc)["peers"][0] for dc in ("dc1", "dc2")}
    res = {
        "scenario": name, "writers": writers, "duration_s": args.duration,
        "workers_per_dc": args.workers, "wan_rtt_ms": rtt_ms,
        "rate_per_dc": rate_per_dc or "max", "writes": ops, "write_errors": errs,
        "write_tps": round(ops / args.duration),
        "drain_after_load_s": round(drain, 2) if drain is not None else None,
        "converged": ok, "records": n if ok else None,
        "peak_ship_rps": peak_ship_rate(rows),
        "ring_gaps": sum(after[dc]["ring_gaps"] - before[dc]["ring_gaps"] for dc in after),
        "wan_loss_pct": loss_pct, "wan_rate_mbit": rate_mbit,
    }
    # Bytes on the wire per shipped record (after varint packing, delta and
    # compression) and the compression ratio, summed over both directions.
    d = lambda f: sum(after[dc].get(f, 0) - before[dc].get(f, 0) for dc in after)  # noqa: E731
    recs, wire, raw = d("records_shipped"), d("wire_bytes_out"), d("raw_bytes_out")
    if recs and wire:
        res["wire_bytes_per_record"] = round(wire / recs, 1)
        res["compression_ratio"] = round(raw / wire, 2)
        res["delta_record_pct"] = round(100.0 * d("delta_records") / recs, 1)
    for src, l in lags.items():
        res[f"lag_{src}_to_{'dc2' if src == 'dc1' else 'dc1'}"] = lag_summary(l)
    cleanup(set_name)
    cleanup(probe_set)
    _ = t_end
    return res, rows


def peak_ship_rate(rows):
    best = 0
    for a, b in zip(rows, rows[1:]):
        dtm = b["t"] - a["t"]
        if dtm <= 0:
            continue
        for dc in ("dc1", "dc2"):
            x, y = a.get(f"{dc}_shipped"), b.get(f"{dc}_shipped")
            if isinstance(x, int) and isinstance(y, int):
                best = max(best, (y - x) / dtm)
    return round(best)


def scenario_partition(name, args, rate_per_dc):
    nf = NetFault()
    run = uuid.uuid4().hex[:6]
    set_name = f"perf_{name}_{run}"
    sampler = Sampler(name)
    sampler.start()
    before = {dc: daemon_stats(dc) for dc in ("dc1", "dc2")}
    log(f"{name}: BLACKHOLE between DCs for {args.partition_sec}s, both DCs writing "
        f"({'max rate' if not rate_per_dc else f'{rate_per_dc}/s per DC'})")
    nf.partition()
    t_part = time.time()
    healed = False
    try:
        procs, q = run_load(["dc1", "dc2"], set_name, args, args.partition_sec, rate_per_dc)
        # Observe the daemons noticing the outage while load runs.
        detect = None
        alarm_lag = 0
        while any(p.is_alive() for p in procs):
            try:
                st = [daemon_stats(dc)["peers"][0] for dc in ("dc1", "dc2")]
                if detect is None and not any(p["connected"] for p in st):
                    detect = time.time() - t_part
                alarm_lag = max(alarm_lag, max(p["lag_ms"] for p in st))
            except Exception:
                pass
            time.sleep(0.5)
        ops, errs = join_load(procs, q)
        log(f"{name}: {ops} writes during outage, healing network")
        nf.heal()
        healed = True
        t_heal = time.time()
        reconnect = wait_connected(args.timeout, idle=False)
        log(f"{name}: daemons reconnected after {reconnect}s - verifying convergence")
        ok, t_conv, n = wait_converged(set_name, args.timeout)
        catchup = time.time() - t_heal if ok else None
        rows = sampler.finish()
    finally:
        if not healed:
            nf.heal()
    after = {dc: daemon_stats(dc) for dc in ("dc1", "dc2")}
    res = {
        "scenario": name, "partition_s": args.partition_sec,
        "rate_per_dc": rate_per_dc or "max", "workers_per_dc": args.workers,
        "writes_during_outage": ops, "write_errors": errs,
        "outage_detect_s": round(detect, 1) if detect is not None else None,
        "max_lag_during_outage_ms": alarm_lag,
        "reconnect_after_heal_s": round(reconnect, 2) if reconnect is not None else None,
        "converged": ok, "converge_after_heal_s": round(catchup, 2) if catchup else None,
        "records": n if ok else None,
        "ring_gaps": sum(after[dc]["peers"][0]["ring_gaps"] -
                         before[dc]["peers"][0]["ring_gaps"] for dc in ("dc1", "dc2")),
        "recovery_scans": sum(after[dc]["peers"][0]["recoveries"] -
                              before[dc]["peers"][0]["recoveries"] for dc in ("dc1", "dc2")),
        "peak_ship_rps": peak_ship_rate(rows),
    }
    cleanup(set_name)
    return res, rows


# ------------------------------------------------------------------------------
# Reporting.
#

def flatten(res):
    out = {}
    for k, v in res.items():
        if isinstance(v, dict):
            for k2, v2 in v.items():
                out[f"{k}.{k2}"] = v2
        elif isinstance(v, list):
            out[k] = "+".join(map(str, v))
        else:
            out[k] = v
    return out


# Compared run-to-run (peak_ship_rps is informational: scan catch-up ships
# fewer, deduplicated records, so lower is not worse).
HEADLINE = ["write_tps", "lag_dc1_to_dc2.p50_ms", "lag_dc1_to_dc2.p99_ms",
            "lag_dc2_to_dc1.p99_ms", "drain_after_load_s",
            "reconnect_after_heal_s", "converge_after_heal_s"]
LOWER_IS_BETTER = {"lag_dc1_to_dc2.p50_ms", "lag_dc1_to_dc2.p99_ms",
                   "lag_dc2_to_dc1.p99_ms", "drain_after_load_s",
                   "reconnect_after_heal_s", "converge_after_heal_s"}


PROFILE_KEYS = ["scenario", "duration_s", "partition_s", "rate_per_dc",
                "wan_rtt_ms", "wan_loss_pct", "wan_rate_mbit", "workers_per_dc"]


RECENT = 8


def compare(history_path, flat, threshold):
    """Compare with the recent runs (up to RECENT) of the same scenario and
    parameters. Returns (report lines, regressed metrics).

    A metric has regressed when it is worse than the worst of those runs by
    more than the threshold. One run against the one before it gives false
    alarms: a saturated scenario differs by a factor of two and more between
    runs of the same build (one-way lag p99 at maximum rate: 0.3 - 1.9 s)."""
    recent = []
    profile = {k: str(flat.get(k, "")) for k in PROFILE_KEYS}
    if os.path.exists(history_path):
        with open(history_path) as f:
            for row in csv.DictReader(f):
                if all(str(row.get(k) or "") == v for k, v in profile.items()):
                    recent.append(row)
    recent = recent[-RECENT:]
    if not recent:
        return [], []
    last = recent[-1]
    lines = [f"    vs the last {len(recent)} run(s) of this scenario, latest "
             f"{last.get('timestamp')} ({last.get('label')}) - median [best .. worst] -> now:"]
    regs = []
    for m in HEADLINE:
        if m not in flat or flat[m] in (None, ""):
            continue
        seen = sorted(float(r[m]) for r in recent if r.get(m) not in (None, ""))
        if not seen:
            continue
        lower = m in LOWER_IS_BETTER
        best, worst = (seen[0], seen[-1]) if lower else (seen[-1], seen[0])
        median, now = seen[len(seen) // 2], float(flat[m])
        if worst == 0:
            worse = False
        else:
            delta = (now - worst) / worst
            worse = delta > threshold if lower else delta < -threshold
        # changes under 50 ms (lags) / 3 s (times) are measurement noise
        noise = (m.endswith("_ms") and abs(now - worst) < 50) or \
            (m.endswith("_s") and abs(now - worst) < 3)
        regressed = worse and not noise
        tag = "  <-- REGRESSION" if regressed else ""
        lines.append(f"    {m:28s} {median:>10.1f} [{best:.1f} .. {worst:.1f}] -> {now:>10.1f}{tag}")
        if regressed:
            regs.append(m)
    return lines, regs


def append_history(path, flat):
    exists = os.path.exists(path)
    fields = list(flat.keys())
    if exists:
        with open(path) as f:
            old = next(csv.reader(f), [])
        fields = old + [k for k in fields if k not in old]
        if fields != old:  # rewrite with the widened header
            with open(path) as f:
                rows = list(csv.DictReader(f))
            with open(path, "w", newline="") as f:
                w = csv.DictWriter(f, fieldnames=fields)
                w.writeheader()
                w.writerows(rows)
    with open(path, "a", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        if not exists:
            w.writeheader()
        w.writerow(flat)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--scenarios", default="steady,oneway,bidir,wan_steady,wan,partition")
    ap.add_argument("--duration", type=int, default=30)
    ap.add_argument("--workers", type=int, default=16, help="load processes per DC")
    ap.add_argument("--keyspace", type=int, default=300000)
    ap.add_argument("--value-size", type=int, default=100)
    ap.add_argument("--wan-rtt-ms", type=int, default=50)
    ap.add_argument("--ocean-rtt-ms", type=int, default=250)
    ap.add_argument("--ocean-loss-pct", type=float, default=0.5)
    ap.add_argument("--ocean-mbit", type=int, default=200, help="per direction")
    ap.add_argument("--ocean-rate", type=int, default=5000, help="writes/s per DC")
    ap.add_argument("--steady-rate", type=int, default=20000, help="writes/s per DC")
    ap.add_argument("--partition-sec", type=int, default=75)
    ap.add_argument("--partition-rate", type=int, default=5000, help="writes/s per DC")
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--regression-threshold", type=float, default=0.25)
    ap.add_argument("--results", default="/results")
    ap.add_argument("--label", default="")
    ap.add_argument("--stamp", default="")
    args = ap.parse_args()

    stamp = args.stamp or dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    outdir = os.path.join(args.results, stamp)
    os.makedirs(outdir, exist_ok=True)
    history = os.path.join(args.results, "history.csv")

    NetFault().clear_all()  # never start from a leftover fault
    if wait_connected(60) is None:
        log("daemons not connected - aborting")
        return 2

    results, all_ok, all_regs = [], True, []
    md = [f"# CE XDR performance run {stamp}", "",
          f"label: `{args.label}`  workers/DC: {args.workers}  keyspace: {args.keyspace}  "
          f"value: {args.value_size} B", ""]
    for name in [s.strip() for s in args.scenarios.split(",") if s.strip()]:
        if name == "oneway":
            res, rows = scenario_load(name, args, ["dc1"])
        elif name == "bidir":
            res, rows = scenario_load(name, args, ["dc1", "dc2"])
        elif name == "steady":
            res, rows = scenario_load(name, args, ["dc1", "dc2"],
                                      rate_per_dc=args.steady_rate)
        elif name == "wan":
            res, rows = scenario_load(name, args, ["dc1"], rtt_ms=args.wan_rtt_ms)
        elif name == "wan_steady":
            res, rows = scenario_load(name, args, ["dc1", "dc2"], rtt_ms=args.wan_rtt_ms,
                                      rate_per_dc=args.steady_rate)
        elif name == "ocean":
            # Trans-oceanic link: long RTT, packet loss, capped bandwidth;
            # both DCs write at a steady rate.
            res, rows = scenario_load(name, args, ["dc1", "dc2"],
                                      rtt_ms=args.ocean_rtt_ms,
                                      rate_per_dc=args.ocean_rate,
                                      loss_pct=args.ocean_loss_pct,
                                      rate_mbit=args.ocean_mbit)
        elif name == "partition":
            res, rows = scenario_partition(name, args, args.partition_rate)
        elif name == "partition_heavy":
            res, rows = scenario_partition(name, args, 0)
        else:
            log(f"unknown scenario {name}")
            return 2
        res["timestamp"] = stamp
        res["label"] = args.label
        flat = flatten(res)
        lines, regs = compare(history, flat, args.regression_threshold)
        append_history(history, flat)
        with open(os.path.join(outdir, f"{name}_timeseries.csv"), "w", newline="") as f:
            keys = sorted({k for r in rows for k in r}, key=lambda k: (k != "t", k))
            w = csv.DictWriter(f, fieldnames=keys)
            w.writeheader()
            w.writerows(rows)
        results.append(res)
        all_ok &= bool(res.get("converged"))
        all_regs += [f"{name}:{r}" for r in regs]

        log(f"{name}: " + json.dumps(res, ensure_ascii=False))
        md.append(f"## {name}")
        md.append("")
        md.append("| metric | value |")
        md.append("|---|---|")
        for k, v in flat.items():
            if k not in ("timestamp", "label", "scenario"):
                md.append(f"| {k} | {v} |")
        if lines:
            md.append("")
            md.append("vs recent runs:")
            md.append("```")
            md.extend(lines)
            md.append("```")
            print("\n".join(lines))
        md.append("")

    with open(os.path.join(outdir, "summary.json"), "w") as f:
        json.dump(results, f, indent=2, ensure_ascii=False)
    with open(os.path.join(outdir, "summary.md"), "w") as f:
        f.write("\n".join(md) + "\n")

    log(f"results: {outdir}")
    if not all_ok:
        log("FAILED: at least one scenario did not converge")
        return 1
    if all_regs:
        log("REGRESSION vs recent runs: " + ", ".join(all_regs))
        return 3
    log("all scenarios converged")
    return 0


if __name__ == "__main__":
    mp.set_start_method("fork")
    sys.exit(main())
