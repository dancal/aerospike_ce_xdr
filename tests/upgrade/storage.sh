#!/usr/bin/env bash
# Data files across server kinds: what happens to a node's file-backed
# namespace when the server beside it changes.
#
#   tests/upgrade/storage.sh [adopt] [xdr-off] [stock] [old-file]      (default: all four)
#   env: SEED, KEEP=1 (leave the bed up), OUT (results; default logs/storage/<stamp>)
#
#   adopt    Stock CE with data -> this tree's server with XDR on the same file
#            (README: installing over a stock node keeps its data). Every
#            record the stock server had is there and reaches the other DC
#            (the first full sync); then both DCs take writes.
#   xdr-off  XDR namespace -> the same server with conflict-resolve-writes
#            false: the same records (deleted ones stay deleted), no tombstones
#            left, writes work. And on again: replication resumes, what was
#            written meanwhile reaches the other DC.
#   stock    XDR namespace -> stock CE on the same file. Stock CE cannot read
#            those records (bin metadata, bin cemeteries); it must REFUSE to
#            start - the device is marked - instead of serving the older
#            copies it can read. The way back is an empty file: wiped, stock
#            CE starts and takes writes.
#   old-file An XDR namespace's file written by the previous release (which
#            did not mark it) -> this tree's server: the same records, and
#            from then on stock CE refuses the file as well.
#
# Single-node bed, DC1's work directory on a volume. Needs this tree's images
# (./build_server.sh, docker compose build); builds the stock CE image
# and the previous release's (tools/build_ref.sh stock / prev) on first use.
set -uo pipefail
# A relative OUT is the caller's, not this repository's (and compose takes a
# relative bind source without "./" for a volume name).
[[ -n ${OUT:-} ]] && OUT=$(realpath -ms "$OUT")
cd "$(dirname "$0")/../.."
ROOT=$PWD
SEED=${SEED:-$(( (RANDOM << 15 | RANDOM) + 1 ))}
OUT=${OUT:-$ROOT/logs/storage/$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT/state"
WHAT=("$@")
[[ ${#WHAT[@]} -eq 0 ]] && WHAT=(adopt xdr-off stock old-file)
THIS=aerospike-ce-xdr-server:latest
STOCK=aerospike-ce-xdr-server:stock
VOLUME=aerospike-ce-xdr_storage-dc1
FAILED=()
N=0

say() { echo "storage: $*"; }

tools/build_ref.sh stock >/dev/null || { say "cannot build the stock CE image"; exit 2; }

cat > "$OUT/override.yml" <<EOF
services:
  server-dc1:
    image: \${STORAGE_IMAGE:-$THIS}
    volumes:
      - storage-dc1:/opt/aerospike/work
      - $OUT/dc1.conf:/etc/aerospike/aerospike.conf:ro
volumes:
  storage-dc1: {}
EOF

bed() { docker compose -f docker-compose.yml -f "$OUT/override.yml" "$@"; }

conf() { # xdr | xdr-off | stock  -> DC1's aerospike.conf (written in place: it is bind-mounted)
  case $1 in
    xdr)     cat config/dc1/aerospike.conf ;;
    xdr-off) sed 's/conflict-resolve-writes true/conflict-resolve-writes false/' config/dc1/aerospike.conf ;;
    stock)   sed -e '/^xdr {/,/^}/d' -e '/conflict-resolve-writes/d' -e '/xdr-tomb-raider-period/d' config/dc1/aerospike.conf ;;
  esac > "$OUT/dc1.conf"
}

dc1() { # <image> <xdr|xdr-off|stock>: DC1's server stopped (clean) and started as this
  conf "$2"
  STORAGE_IMAGE=$1 bed up -d --no-deps --force-recreate --wait -t 30 server-dc1 >/dev/null 2>&1
}

fresh() { # <DC1 image> <DC1 config> [services...]: an empty bed
  bed --profile test down -v --remove-orphans -t 5 >/dev/null 2>&1
  conf "$2"
  local image=$1
  shift 2
  STORAGE_IMAGE=$image bed up -d --wait "$@" >/dev/null 2>&1
}

t() {
  docker run --rm --name "aerospike-ce-xdr-storage-tests-$$-$SECONDS-$RANDOM" --network aerospike-ce-xdr-net \
    -u "$(id -u):$(id -g)" -e PYTHONDONTWRITEBYTECODE=1 -e DC1_HOST=server-dc1 -e DC2_HOST=server-dc2 \
    -e COMPOSE_PREFIX=aerospike-ce-xdr -v "$ROOT/tests:/tests:ro" -v "$OUT/state:/state" -w /tests \
    aerospike-ce-xdr-tests:latest "$@"
}

run() { # <set> <seconds> [--dcs dc1]
  local set=$1 secs=$2
  shift 2
  N=$((N + 1))
  t python scenario.py run --state "/state/$set.pkl" --stop-file "/state/$set.stop" --set "$set" \
    --seed "$((SEED + N))" --seconds "$secs" "$@" | tail -1 | sed 's/^/storage:     /'
}

# A step: "<what must hold>" command...; a failed step fails the scenario and skips its rest.
step() {
  local what=$1
  shift
  [[ $OK == 1 ]] || return 0
  if "$@" > "$OUT/step.log" 2>&1; then
    say "  ok    $what"
  else
    say "  FAIL  $what"
    sed 's/^/storage:        /' "$OUT/step.log" | cut -c1-240 | tail -25
    OK=0
  fi
}

logs() { # <scenario>
  mkdir -p "$OUT/logs-$1"
  local c
  for c in $(docker ps -a --format '{{.Names}}' | grep -E '^aerospike-ce-xdr-(server|daemon)-dc[12]$'); do
    docker logs "$c" > "$OUT/logs-$1/$c.log" 2>&1
  done
}

stock_refuses() {
  conf stock
  STORAGE_IMAGE=$STOCK bed up -d --no-deps --force-recreate -t 30 server-dc1 >/dev/null 2>&1
  local i state
  for i in $(seq 1 30); do
    state=$(docker inspect -f '{{.State.Status}} {{if .State.Health}}{{.State.Health.Status}}{{end}}' aerospike-ce-xdr-server-dc1)
    case $state in
      # The log goes to a file first: "docker logs | grep -m1" ends the
      # pipeline early, and under pipefail that fails a check that matched.
      exited*) docker logs aerospike-ce-xdr-server-dc1 > "$OUT/stock-refuses.log" 2>&1
               grep -m1 "single-bin" "$OUT/stock-refuses.log" && return 0
               echo "stock CE exited, but not for the device mark:"; tail -5 "$OUT/stock-refuses.log"; return 1 ;;
      *healthy) [[ $state == *unhealthy ]] || {
                  echo "stock CE STARTED on the file of an XDR namespace:"
                  docker logs aerospike-ce-xdr-server-dc1 2>&1 | grep -c "bad flat record" | sed 's/$/ records it could not read (older copies are served instead)/'
                  return 1; } ;;
    esac
    sleep 1
  done
  echo "stock CE neither started nor stopped: $state"
  return 1
}

wipe() {
  bed stop -t 10 server-dc1 >/dev/null 2>&1
  docker run --rm --name "aerospike-ce-xdr-storage-wipe-$$" -v "$VOLUME:/w" --entrypoint rm "$STOCK" -f /w/test.dat
}

scenario_adopt() {
  fresh "$STOCK" stock server-dc1 server-dc2 daemon-dc2
  step "stock CE at DC1 takes writes" t python scenario.py ready --servers-only --timeout 60
  [[ $OK == 1 ]] && run ad_stock 8 --dcs dc1
  # A cold start of the stock server first: records it deleted without a
  # tombstone may be back from the file - its own behaviour, settled here.
  step "stock CE restarted" dc1 "$STOCK" stock
  step "what DC1 holds under stock CE (snapshot)" t python scenario.py snapshot --state /state/ad_stock.pkl --dc dc1 --out /state/ad_stock.snap
  step "this tree's server with XDR starts on the stock file" dc1 "$THIS" xdr
  step "its daemon starts" bed up -d --wait daemon-dc1
  step "DC1 holds every record the stock server had" t python scenario.py same --snapshot /state/ad_stock.snap --dc dc1 --timeout 30
  step "DC2 received every one of them (first full sync)" t python scenario.py same --snapshot /state/ad_stock.snap --dc dc2 --timeout 180
  step "bed ready" t python scenario.py ready --timeout 120
  [[ $OK == 1 ]] && run ad_both 8
  step "writes at both DCs replicate and converge" t python scenario.py check --state /state/ad_both.pkl --timeout 120
  step "the adopted records are still the same at both DCs" t python scenario.py same --snapshot /state/ad_stock.snap --dc dc2
}

scenario_xdr_off() {
  fresh "$THIS" xdr
  step "bed ready" t python scenario.py ready --timeout 120
  [[ $OK == 1 ]] && run off_before 8
  step "XDR namespace converged" t python scenario.py check --state /state/off_before.pkl --timeout 120
  step "what DC1 holds (snapshot)" t python scenario.py snapshot --state /state/off_before.pkl --dc dc1 --out /state/off_before.snap
  step "daemon stopped" bed stop -t 10 daemon-dc1
  step "the server starts with conflict-resolve-writes false" dc1 "$THIS" xdr-off
  step "DC1 holds the same records, deleted ones stay deleted" t python scenario.py same --snapshot /state/off_before.snap --dc dc1
  step "no tombstones left (cemeteries dropped)" t python scenario.py stat --dc dc1 --name tombstones --expect 0 --timeout 30
  [[ $OK == 1 ]] && run off_during 5 --dcs dc1
  step "writes work without XDR" t python scenario.py check --state /state/off_during.pkl --only dc1
  # Without XDR a delete leaves no tombstone: a cold start may bring such
  # records back from the file (stock behaviour) - settled by one restart.
  step "restarted once more without XDR" dc1 "$THIS" xdr-off
  step "what DC1 wrote meanwhile (snapshot)" t python scenario.py snapshot --state /state/off_during.pkl --dc dc1 --out /state/off_during.snap
  step "the server starts with XDR again" dc1 "$THIS" xdr
  step "its daemon starts" bed up -d --wait --force-recreate daemon-dc1
  step "bed ready" t python scenario.py ready --timeout 120
  step "what DC1 wrote without XDR reaches DC2" t python scenario.py same --snapshot /state/off_during.snap --dc dc2 --timeout 180
  step "the records from before are intact at both DCs" t python scenario.py check --state /state/off_before.pkl --timeout 60
  [[ $OK == 1 ]] && run off_after 6
  step "replication works again" t python scenario.py check --state /state/off_after.pkl --timeout 120
}

scenario_stock() {
  fresh "$THIS" xdr
  step "bed ready" t python scenario.py ready --timeout 120
  [[ $OK == 1 ]] && run st_xdr 8
  step "XDR namespace converged" t python scenario.py check --state /state/st_xdr.pkl --timeout 120
  step "daemon stopped" bed stop -t 10 daemon-dc1
  step "stock CE refuses to start on the XDR namespace's file" stock_refuses
  step "file wiped" wipe
  step "stock CE starts on the empty file" dc1 "$STOCK" stock
  [[ $OK == 1 ]] && run st_stock 4 --dcs dc1
  step "and takes writes" t python scenario.py check --state /state/st_stock.pkl --only dc1
}

scenario_old_file() {
  local name prev
  name=$(tools/build_ref.sh prev 2>"$OUT/build_ref_prev.log" | tail -1)
  prev=aerospike-ce-xdr-server:ref-$name
  if [[ -z $name ]] || ! docker image inspect "$prev" >/dev/null 2>&1; then
    say "  FAIL  the previous release's server image (tools/build_ref.sh prev; $OUT/build_ref_prev.log)"
    OK=0
    return
  fi
  say "  previous release: $name"
  fresh "$prev" xdr server-dc1 server-dc2
  step "the previous release at DC1 takes writes on an XDR namespace" t python scenario.py ready --servers-only --timeout 60
  [[ $OK == 1 ]] && run old_prev 8 --dcs dc1
  step "what DC1 holds under the previous release (snapshot)" t python scenario.py snapshot --state /state/old_prev.pkl --dc dc1 --out /state/old_prev.snap
  step "this tree's server starts on that file" dc1 "$THIS" xdr
  step "DC1 holds the same records, deleted ones stay deleted" t python scenario.py same --snapshot /state/old_prev.snap --dc dc1 --timeout 30
  step "stock CE refuses the file from now on" stock_refuses
}

docker compose -f docker-compose.cluster.yml --profile test --profile monitoring down -v --remove-orphans -t 5 >/dev/null 2>&1
say "seed $SEED"
for w in "${WHAT[@]}"; do
  case $w in adopt|xdr-off|stock|old-file) ;; *) say "unknown scenario $w (adopt xdr-off stock old-file)"; exit 2 ;; esac
  say "$w"
  OK=1
  "scenario_${w//-/_}"
  logs "$w"
  [[ $OK == 1 ]] || FAILED+=("$w")
done
[[ ${KEEP:-0} == 1 ]] || bed --profile test down -v --remove-orphans -t 5 >/dev/null 2>&1
if [[ ${#FAILED[@]} -eq 0 ]]; then
  say "PASS (${WHAT[*]}; seed $SEED; results in ${OUT#"$ROOT"/})"
  echo "PASS: ${WHAT[*]}; seed $SEED" > "$OUT/result.txt"
  exit 0
fi
say "FAIL: ${FAILED[*]} (of ${WHAT[*]}; seed $SEED; results in ${OUT#"$ROOT"/})"
echo "FAIL: ${FAILED[*]}; seed $SEED" > "$OUT/result.txt"
exit 1
