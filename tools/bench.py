#!/usr/bin/env python3
"""Rough shipping benchmark: N writes on DC1 (T threads) -> time until all on DC2."""
import sys, threading, time, uuid
import aerospike

N = int(sys.argv[1]) if len(sys.argv) > 1 else 20000
T = int(sys.argv[2]) if len(sys.argv) > 2 else 8
c1 = aerospike.client({"hosts": [("server-dc1", 3000)]}).connect()
c2 = aerospike.client({"hosts": [("server-dc2", 3000)]}).connect()
s = "bench_" + uuid.uuid4().hex[:6]

def work(t):
    for i in range(t, N, T):
        c1.put(("test", s, i), {"v": i, "pad": "x" * 100})

t0 = time.time()
ts = [threading.Thread(target=work, args=(t,)) for t in range(T)]
[t.start() for t in ts]; [t.join() for t in ts]
t_write = time.time() - t0
while True:
    n = sum(1 for _ in c2.query("test", s).results())
    if n == N:
        break
    time.sleep(0.05)
t_all = time.time() - t0
print(f"{N} writes in {t_write:.2f}s ({N/t_write:.0f}/s); all on DC2 after {t_all:.2f}s "
      f"(drain lag after last write {t_all - t_write:.2f}s)")
