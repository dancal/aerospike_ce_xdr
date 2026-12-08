#!/usr/bin/env bash
# CE XDR performance / resilience runner - repeatable, results kept in
# perf_results/<stamp>/ and appended to perf_results/history.csv; each run is
# compared with the recent runs (up to 8) of the same scenario.
#
#   ./run_performance.sh                    # standard: steady,oneway,bidir,wan_steady,wan,partition (~8 min)
#   ./run_performance.sh --quick            # steady,oneway,partition, short (~3 min)
#   ./run_performance.sh --full             # + partition_heavy (ring overflow), 60 s loads
#   ./run_performance.sh --scenarios partition --partition-sec 120
#   ./run_performance.sh --scenarios ocean  # 250 ms RTT, 0.5% loss, 200 Mbit/s cap
#   ./run_performance.sh --repeat 0 --interval 3600   # forever, hourly (Ctrl-C to stop)
#   ./run_performance.sh --long-outage 4       # time-compressed long outage (see
#                                              # tools/long_outage.py); small ring
#                                              # forces the overflow -> scan path
#
# Options: --scenarios LIST --duration S --workers N --keyspace N --value-size B
#          --wan-rtt-ms MS --ocean-rtt-ms MS --ocean-loss-pct P --ocean-mbit N
#          --ocean-rate N --steady-rate N --partition-sec S --partition-rate N --threshold F
#          --label TXT --rebuild --repeat N --interval S --fresh
# Exit: 0 ok, 1 not converged, 3 regression: worse than the worst of the recent
#       runs by more than the threshold.
set -euo pipefail
cd "$(dirname "$0")"

SCENARIOS="steady,oneway,bidir,wan_steady,wan,partition"
DURATION=30 WORKERS=16 KEYSPACE=300000 VALUE_SIZE=100 WAN_RTT=50 STEADY_RATE=20000
PART_SEC=75 PART_RATE=5000 THRESHOLD=0.25 LABEL="" REBUILD=0 REPEAT=1
OCEAN_RTT=250 OCEAN_LOSS=0.5 OCEAN_MBIT=200 OCEAN_RATE=5000
INTERVAL=0 FRESH=0 LONG_OUTAGE="" LONG_RATE=1500 LONG_WORKERS=4 LONG_RING=262144

while [[ $# -gt 0 ]]; do
  case "$1" in
    --quick) SCENARIOS="steady,oneway,partition"; DURATION=10; PART_SEC=65 ;;
    --full) SCENARIOS="steady,oneway,bidir,wan_steady,wan,partition,partition_heavy"; DURATION=60 ;;
    --scenarios) SCENARIOS="$2"; shift ;;
    --duration) DURATION="$2"; shift ;;
    --workers) WORKERS="$2"; shift ;;
    --keyspace) KEYSPACE="$2"; shift ;;
    --value-size) VALUE_SIZE="$2"; shift ;;
    --wan-rtt-ms) WAN_RTT="$2"; shift ;;
    --steady-rate) STEADY_RATE="$2"; shift ;;
    --ocean-rtt-ms) OCEAN_RTT="$2"; shift ;;
    --ocean-loss-pct) OCEAN_LOSS="$2"; shift ;;
    --ocean-mbit) OCEAN_MBIT="$2"; shift ;;
    --ocean-rate) OCEAN_RATE="$2"; shift ;;
    --partition-sec) PART_SEC="$2"; shift ;;
    --partition-rate) PART_RATE="$2"; shift ;;
    --threshold) THRESHOLD="$2"; shift ;;
    --label) LABEL="$2"; shift ;;
    --rebuild) REBUILD=1 ;;
    --fresh) FRESH=1 ;;
    --repeat) REPEAT="$2"; shift ;;
    --long-outage) LONG_OUTAGE="$2"; shift ;;
    --long-rate) LONG_RATE="$2"; shift ;;
    --long-workers) LONG_WORKERS="$2"; shift ;;
    --long-ring) LONG_RING="$2"; shift ;;
    --interval) INTERVAL="$2"; shift ;;
    -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
  shift
done

mkdir -p perf_results

if [[ $REBUILD == 1 ]]; then
  ./build_server.sh
  docker compose build
  docker compose --profile test build tests
fi
tools/gen_test_keys.sh >/dev/null  # peer-link keys / certificates (kept if present)
docker image inspect aerospike-ce-xdr-nettools:latest >/dev/null 2>&1 ||
  docker build -q -t aerospike-ce-xdr-nettools:latest -f docker/nettools.Dockerfile docker >/dev/null

if [[ $FRESH == 1 ]]; then
  docker compose down >/dev/null 2>&1 || true
fi
docker compose up -d --wait >/dev/null 2>&1 || docker compose up -d

# Label defaults to the code under test.
if [[ -z $LABEL ]]; then
  LABEL="srv:$(md5sum patches/ce-xdr.patch 2>/dev/null | cut -c1-8) d:$(cat daemon/src/* | md5sum | cut -c1-8)"
fi

if [[ -n $LONG_OUTAGE ]]; then
  # Long-outage run: restart the servers with a small change ring so the
  # outage overflows it (as any 60+ min outage at production rates would),
  # then restore the default ring afterwards.
  STAMP=$(date +%Y%m%d-%H%M%S)
  SINCE=$(date -u +%Y-%m-%dT%H:%M:%SZ)
  echo "=== long outage ($STAMP) ${LONG_OUTAGE} min, ring=${LONG_RING}"
  CE_XDR_RING_ENTRIES=$LONG_RING docker compose up -d --wait --force-recreate \
    server-dc1 server-dc2 daemon-dc1 daemon-dc2 >/dev/null 2>&1
  set +e
  docker compose --profile test run --rm -T \
    -v "$PWD/tools:/tools:ro" -v "$PWD/perf_results:/results" tests \
    python /tools/long_outage.py --stamp "$STAMP" --outage-min "$LONG_OUTAGE" \
      --rate "$LONG_RATE" --workers "$LONG_WORKERS"
  rc=$?
  set -e
  docker run --rm -v "$PWD/perf_results:/r" --entrypoint chown aerospike-ce-xdr-tests:latest \
    -R "$(id -u):$(id -g)" /r
  docker compose logs --no-color --since "$SINCE" daemon-dc1 daemon-dc2 \
    > "perf_results/long-outage-$STAMP/daemon.log" 2>&1 || true
  docker compose up -d --wait --force-recreate \
    server-dc1 server-dc2 daemon-dc1 daemon-dc2 >/dev/null 2>&1
  echo "=== long outage exit $rc - perf_results/long-outage-$STAMP/summary.json"
  exit $rc
fi

rc_all=0
i=0
while [[ $REPEAT == 0 || $i -lt $REPEAT ]]; do
  i=$((i + 1))
  STAMP=$(date +%Y%m%d-%H%M%S)
  SINCE=$(date -u +%Y-%m-%dT%H:%M:%SZ)
  echo "=== run $i ($STAMP) scenarios=$SCENARIOS label='$LABEL'"
  set +e
  docker compose --profile test run --rm -T \
    -v "$PWD/tools:/tools:ro" -v "$PWD/perf_results:/results" tests \
    python /tools/perf.py --stamp "$STAMP" --scenarios "$SCENARIOS" \
      --duration "$DURATION" --workers "$WORKERS" --keyspace "$KEYSPACE" \
      --value-size "$VALUE_SIZE" --wan-rtt-ms "$WAN_RTT" --steady-rate "$STEADY_RATE" \
      --partition-sec "$PART_SEC" --partition-rate "$PART_RATE" \
      --ocean-rtt-ms "$OCEAN_RTT" --ocean-loss-pct "$OCEAN_LOSS" \
      --ocean-mbit "$OCEAN_MBIT" --ocean-rate "$OCEAN_RATE" \
      --regression-threshold "$THRESHOLD" --label "$LABEL"
  rc=$?
  set -e
  # Container ran as root - hand the results back to the invoking user.
  docker run --rm -v "$PWD/perf_results:/r" --entrypoint chown aerospike-ce-xdr-tests:latest \
    -R "$(id -u):$(id -g)" /r
  mkdir -p "perf_results/$STAMP"
  docker compose logs --no-color --since "$SINCE" daemon-dc1 daemon-dc2 \
    > "perf_results/$STAMP/daemon.log" 2>&1 || true
  echo "=== run $i exit $rc - perf_results/$STAMP/summary.md"
  [[ $rc -ne 0 ]] && rc_all=$rc
  if [[ $REPEAT == 0 || $i -lt $REPEAT ]]; then sleep "$INTERVAL"; fi
done
exit $rc_all
