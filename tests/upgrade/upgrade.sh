#!/usr/bin/env bash
# Rolling upgrade from another version of this project to this tree, under a
# workload, checked by the oracle of tests/chaos.py:
#
#   tests/upgrade/upgrade.sh [prev|<git ref>]        (default: prev - the release
#                                                     before this one)
#   env: SEED, KEEP=1 (leave the bed up), OUT (results; default logs/upgrade/<stamp>),
#        MIXED_LINK=must  (fail if the two versions do not replicate with each other)
#
# The cluster bed (3 + 3 nodes, RF 2) starts entirely on the old version - its
# images AND its configuration files, as a package upgrade keeps them - with a
# data volume per node. Then:
#
#   1. old <-> old               the scenario holds on the old version at all
#   2. DC2 -> new, node by node  under writes: old and new servers in one cluster
#   3. old DC1 <-> new DC2       under writes: the peer link between the versions
#                                (reported; required only with MIXED_LINK=must)
#   4. DC1 -> new, node by node  under writes
#   5. new <-> new               everything written in 1-4 is where its writer left
#                                it at both DCs; the replication and conflict tests
#                                pass on the upgraded bed; every node reports the
#                                new version; no crash in any log
#
# Needs the images of this tree (./build_server.sh, docker compose build).
set -uo pipefail
# A relative OUT is the caller's, not this repository's (and compose takes a
# relative bind source without "./" for a volume name).
[[ -n ${OUT:-} ]] && OUT=$(realpath -ms "$OUT")
cd "$(dirname "$0")/../.."
ROOT=$PWD
FROM=${1:-prev}
SEED=${SEED:-$(( (RANDOM << 15 | RANDOM) + 1 ))}
OUT=${OUT:-$ROOT/logs/upgrade/$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT/state"
NEW=$(tr -d '[:space:]' < VERSION)

say() { echo "upgrade: $*"; }
fail() { say "FAIL - $*"; RESULT=FAIL; finish; }

OLD=$(tools/build_ref.sh "$FROM" | tail -1) || { echo "upgrade: cannot build $FROM"; exit 2; }
[[ $OLD != "$NEW" ]] || { say "$FROM is this version ($NEW) - nothing to upgrade from"; exit 2; }
TREE=$ROOT/temps/ref/$OLD/tree
[[ -f $TREE/docker-compose.cluster.yml ]] || { say "$OLD has no cluster bed"; exit 2; }
declare -A IMG_S=([old]=aerospike-ce-xdr-server:ref-$OLD [new]=aerospike-ce-xdr-server:latest)
declare -A IMG_D=([old]=aerospike-ce-xdr-daemon:ref-$OLD [new]=aerospike-ce-xdr-daemon:latest)
NODES=(dc1-n1 dc1-n2 dc1-n3 dc2-n1 dc2-n2 dc2-n3)
declare -A VER
for n in "${NODES[@]}"; do VER[$n]=old; done
# Where the tests reach the daemons' STATS: the old configuration's admin-listen;
# without one (and without TLS) the peer port answers.
ADMIN_PORT=$(awk '$1 == "admin-listen" { n = split($2, a, ":"); print a[n] }' "$TREE/config/cluster/dc1/aerospike-ce-xdr.conf")
ADMIN_PORT=${ADMIN_PORT:-3100}
RESULT=PASS
MIXED="not tested"
STATES=()

override() {
  local x
  {
    echo "services:"
    for x in "${NODES[@]}"; do
      printf '  server-%s:\n    image: %s\n    volumes: ["upg-%s:/opt/aerospike/work"]\n' "$x" "${IMG_S[${VER[$x]}]}" "$x"
      printf '  daemon-%s:\n    image: %s\n' "$x" "${IMG_D[${VER[$x]}]}"
    done
    echo "volumes:"
    for x in "${NODES[@]}"; do echo "  upg-$x: {}"; done
  } > "$OUT/override.yml"
}

bed() { docker compose -f "$TREE/docker-compose.cluster.yml" -f "$OUT/override.yml" "$@"; }

t() { # this tree's tests, on the bed's network
  docker run --rm --name "aerospike-ce-xdr-upgrade-tests-$$-$SECONDS-$RANDOM" --network aerospike-ce-xdr-cluster-net \
    -u "$(id -u):$(id -g)" -e PYTHONDONTWRITEBYTECODE=1 -e DC1_HOST=server-dc1-n1 -e DC2_HOST=server-dc2-n1 \
    -e CLUSTER_NODES=3 -e COMPOSE_PREFIX=aerospike-ce-xdr-cluster -e EXPECT_VERSION="$NEW" -e ADMIN_PORT="$ADMIN_PORT" \
    -v "$ROOT/tests:/tests:ro" -v "$OUT/state:/state" -w /tests aerospike-ce-xdr-tests:latest "$@"
}

workload_start() { # <tag>
  rm -f "$OUT/state/$1.stop"
  t python scenario.py run --state "/state/$1.pkl" --stop-file "/state/$1.stop" \
    --set "upg_$1" --seed "$((SEED + ${#STATES[@]}))" > "$OUT/workload-$1.log" 2>&1 &
  WL=$!
  STATES+=(--state "/state/$1.pkl")
  sleep 3
}

workload_stop() { # <tag>
  touch "$OUT/state/$1.stop"
  wait "$WL" || { cat "$OUT/workload-$1.log"; fail "the workload of step $1 did not finish"; }
  say "  $(tail -1 "$OUT/workload-$1.log")"
}

upgrade_node() { # like a package upgrade: daemon down, server down, new binaries, server up, daemon up
  local n=$1
  bed stop -t 10 "daemon-$n" >/dev/null 2>&1
  VER[$n]=new
  override
  bed up -d --no-deps --wait -t 30 "server-$n" >/dev/null 2>&1 || fail "server-$n did not start on the new version"
  bed up -d --no-deps --force-recreate "daemon-$n" >/dev/null 2>&1 || fail "daemon-$n did not start on the new version"
  t python scenario.py ready --servers-only --timeout 240 >/dev/null || fail "cluster not whole after upgrading $n"
  say "  $n -> $NEW"
}

CRASH='terminate called|Segmentation fault|SIGSEGV|SIGABRT|stacktrace: frame|ERROR: AddressSanitizer'

finish() {
  local c crashed=""
  touch "$OUT"/state/p1.stop "$OUT"/state/p2.stop "$OUT"/state/p3.stop "$OUT"/state/p4.stop
  docker ps --format '{{.Names}}' | grep "^aerospike-ce-xdr-upgrade-tests-$$-" | xargs -r docker stop -t 20 >/dev/null 2>&1
  mkdir -p "$OUT/logs"
  for c in $(docker ps -a --format '{{.Names}}' | grep -E '^aerospike-ce-xdr-cluster-(server|daemon)-'); do
    docker logs "$c" > "$OUT/logs/$c.log" 2>&1
    # Only this tree's processes are on trial (the old version may well have
    # defects this one fixed - its daemons' logs are not judged).
    case $(docker inspect -f '{{.Config.Image}}' "$c") in
      *:latest) grep -qE "$CRASH" "$OUT/logs/$c.log" && crashed+=" $c" ;;
    esac
  done
  if [[ -n $crashed ]]; then
    say "crash output in the logs of:$crashed"
    RESULT=FAIL
  fi
  [[ ${KEEP:-0} == 1 ]] || bed --profile test --profile monitoring down -v --remove-orphans -t 5 >/dev/null 2>&1
  say "$OLD -> $NEW: $RESULT (link between the versions: $MIXED; seed $SEED; results in ${OUT#"$ROOT"/})"
  echo "$OLD -> $NEW: $RESULT; link between the versions: $MIXED; seed $SEED" > "$OUT/result.txt"
  [[ $RESULT == PASS ]] && exit 0
  exit 1
}

say "$OLD -> $NEW, seed $SEED"
docker compose -f docker-compose.yml --profile test down --remove-orphans -t 5 >/dev/null 2>&1
docker compose -f docker-compose.cluster.yml --profile test --profile monitoring down -v --remove-orphans -t 5 >/dev/null 2>&1
override
bed up -d --wait >/dev/null 2>&1 || fail "the bed did not start on $OLD"
t python scenario.py ready --servers-only --timeout 120 >/dev/null || fail "the $OLD bed is not ready"

say "1. $OLD <-> $OLD"
workload_start p1; sleep 12; workload_stop p1
t python scenario.py check --servers-only "${STATES[@]}" --timeout 90 ||
  fail "the scenario does not hold on $OLD itself (before any upgrade)"

say "2. DC2 -> $NEW node by node, under writes"
workload_start p2
for n in dc2-n1 dc2-n2 dc2-n3; do upgrade_node "$n"; done
workload_stop p2

say "3. $OLD DC1 <-> $NEW DC2, under writes"
workload_start p3; sleep 12; workload_stop p3
if t python scenario.py check --servers-only "${STATES[@]}" --timeout 90 > "$OUT/mixed-link.log" 2>&1; then
  MIXED="replicates"
else
  MIXED="does NOT replicate"
  tail -5 "$OUT/mixed-link.log" | sed 's/^/     /'
  [[ ${MIXED_LINK:-may} == must ]] && fail "$OLD and $NEW do not replicate with each other"
fi
say "  link $OLD <-> $NEW: $MIXED"

say "4. DC1 -> $NEW node by node, under writes"
workload_start p4
for n in dc1-n1 dc1-n2 dc1-n3; do upgrade_node "$n"; done
workload_stop p4

say "5. $NEW <-> $NEW: everything written during the upgrade"
t python scenario.py check "${STATES[@]}" --timeout 240 || fail "data written during the upgrade is not where it must be"
t pytest -q -p no:cacheprovider test_bed.py test_replication.py test_conflicts.py > "$OUT/tests-after.log" 2>&1 ||
  { tail -30 "$OUT/tests-after.log"; fail "tests fail on the upgraded bed"; }
say "  $(tail -1 "$OUT/tests-after.log")"
finish
