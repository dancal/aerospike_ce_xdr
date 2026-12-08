#!/usr/bin/env bash
# The server beyond the Community Edition's limits - the nodes of a cluster (8),
# the namespaces (2), a node's storage (5 TiB / 8 of unique data). The server
# patch raises them to 256 nodes and 32 namespaces and drops the third.
#
#   tests/limits/limits.sh [--stock] [--grow]
#   env: KEEP=1 (leave the nodes up), OUT (results; default logs/limits/<stamp>)
#
# Nine nodes with tests/limits/aerospike.conf - 9 mesh seeds, 3 namespaces,
# 4 TiB of (sparse) device files each - form one cluster and serve the three
# namespaces (tests/limits/check.py).
#
#   --stock  The control, first: Aerospike CE as published (tools/build_ref.sh
#            stock, built on first use) refuses that file for the seeds, for
#            the namespaces and for the storage - each alone - and starts
#            once all three are within its limits. So the file is beyond the
#            limits, and wrong in nothing else.
#   --grow   The way there from a stock CE cluster at its limit: eight stock
#            nodes with data; a ninth node - this tree's server - is kept out
#            (stock CE logs "exceeding maximum supported cluster size 8") and
#            the eight are not disturbed; the eight are replaced by this
#            tree's server one at a time, the cluster stable in between; then
#            nodes nine and ten join. Every record is there at each step.
#
# The suite on 10 + 10 nodes with XDR is ./verify.sh cluster10. Needs this
# tree's server image (./build_server.sh).
set -uo pipefail
# A relative OUT is the caller's, not this repository's (and compose takes a
# relative bind source without "./" for a volume name).
[[ -n ${OUT:-} ]] && OUT=$(realpath -ms "$OUT")
cd "$(dirname "$0")/../.."
ROOT=$PWD
OUT=${OUT:-$ROOT/logs/limits/$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT"
CONF=tests/limits/aerospike.conf
THIS=aerospike-ce-xdr-server:latest
STOCK_IMAGE=aerospike-ce-xdr-server:stock
STOCK=aerospike-ce-xdr-limits-stock
FAILED=()
DONE=()
WITH_STOCK=0
WITH_GROW=0
for a in "$@"; do
  case $a in
    --stock) WITH_STOCK=1 ;;
    --grow)  WITH_GROW=1 ;;
    *) echo "usage: tests/limits/limits.sh [--stock] [--grow]" >&2; exit 2 ;;
  esac
done

say() { echo "limits: $*"; }
bed() { docker compose -f tests/limits/compose.yml "$@"; }
down() { bed --profile test --profile stock down -v --remove-orphans -t 5 >/dev/null 2>&1; }

# variant seeds|namespaces|storage|none: the file with that one excess only.
variant() {
  local f=$OUT/$1.conf
  cp "$CONF" "$f"
  [[ $1 == seeds ]]      || sed -i '/mesh-seed-address-port limits-n9 /d' "$f"
  [[ $1 == namespaces ]] || sed -i '/^namespace second {/,/^}/d' "$f"
  [[ $1 == storage ]]    || sed -i 's/filesize 2T/filesize 1G/' "$f"
  echo "$f"
}

# stock <variant>: prints "started", or the line stock CE stopped with.
stock() {
  local i state
  LIMITS_STOCK_CONF=$(variant "$1") bed --profile stock up -d --force-recreate stock >/dev/null 2>&1
  for i in $(seq 1 60); do
    state=$(docker inspect -f '{{.State.Status}} {{if .State.Health}}{{.State.Health.Status}}{{end}}' $STOCK 2>/dev/null)
    case $state in
      exited*) break ;;
      "running healthy") echo started; break ;;
    esac
    sleep 1
  done
  docker logs $STOCK > "$OUT/stock-$1.log" 2>&1
  [[ $state == exited* ]] && grep -m1 -E "CRITICAL|FAILED ASSERTION" "$OUT/stock-$1.log" | sed 's/^.*GMT: //'
  [[ $state == exited* || $state == "running healthy" ]] || echo "neither started nor stopped ($state)"
}

refuses() { # <variant> <what stock CE says>
  local got
  got=$(stock "$1")
  if [[ $got == *"$2"* ]]; then
    say "  ok    stock CE refuses the $1 alone: $2"
  else
    say "  FAIL  stock CE on the $1 alone: ${got:-no message} (want: $2)"
    FAILED+=("stock-$1")
  fi
}

# -- growing out of a stock CE cluster ----------------------------------------------

gbed() { docker compose --env-file "$OUT/grow.env" -f tests/limits/compose.yml -f "$OUT/grow.yml" "$@"; }
gcheck() { gbed --profile test run --rm -T check "$@"; }

OK=1
step() { # <what> <command...>: skipped once a step has failed
  local what=$1
  shift
  [[ $OK == 1 ]] || return 0
  if "$@" > "$OUT/step.log" 2>&1; then
    say "  ok    $what"
  else
    say "  FAIL  $what"
    tail -8 "$OUT/step.log" | sed 's/^/        /'
    OK=0
  fi
}

image_of() { sed -i "s#^N$1=.*#N$1=$2#" "$OUT/grow.env"; }

ninth_kept_out() {
  local i
  gbed up -d limits-n9 || return 1
  # The log goes to a file first: "docker logs | grep -q" ends the pipeline
  # early, and under pipefail that fails a check that matched.
  for i in $(seq 1 30); do
    docker logs aerospike-ce-xdr-limits-n1 > "$OUT/grow-n1.log" 2>&1
    grep -q "exceeding maximum supported cluster size 8" "$OUT/grow-n1.log" && break
    sleep 1
  done
  grep -m1 "exceeding maximum supported cluster size 8" "$OUT/grow-n1.log" | sed 's/^.*GMT: //' || {
    echo "the stock nodes did not report the ninth node"; return 1; }
  sleep 5
  gcheck stable 8 && gcheck verify 8 && gbed stop -t 10 limits-n9
}

hold_data() { gcheck stable 8 && gcheck write 8 && gcheck verify 8; }

join_two() { gbed up -d --wait limits-n9 limits-n10 && gcheck stable 10; }

replace_node() { # <n>: stock CE -> this tree's server (a new, empty node; migrations fill it)
  image_of "$1" "$THIS"
  gbed up -d --no-deps --wait limits-n"$1" || return 1
  [[ $(docker inspect -f '{{.Config.Image}}' "aerospike-ce-xdr-limits-n$1") == "$THIS" ]] || {
    echo "node $1 still runs $(docker inspect -f '{{.Config.Image}}' "aerospike-ce-xdr-limits-n$1")"; return 1; }
  gcheck stable 8
}

grow() {
  local conf i
  conf=$(variant none)        # within the CE limits - the stock nodes start on it
  for i in $(seq 1 8); do echo "N$i=$STOCK_IMAGE"; done > "$OUT/grow.env"
  for i in 9 10; do echo "N$i=$THIS"; done >> "$OUT/grow.env"
  {
    echo "services:"
    for i in $(seq 1 10); do
      echo "  limits-n$i:"
      echo "    image: \${N$i}"
      if [[ $i == 10 ]]; then
        echo "    container_name: aerospike-ce-xdr-limits-n10"
        echo "    hostname: limits-n10"
        echo '    restart: "no"'
        echo '    healthcheck: { test: ["CMD", "bash", "-c", "echo > /dev/tcp/127.0.0.1/3000"], interval: 2s, timeout: 2s, retries: 30 }'
        echo "    networks: [aerospike-ce-xdr-limits-net]"
      fi
      echo "    volumes:"
      echo "      - $conf:/etc/aerospike/aerospike.conf:ro"
    done
  } > "$OUT/grow.yml"
  down
  step "eight stock CE nodes form a cluster" gbed up -d --wait limits-n{1..8}
  step "... and hold data" hold_data
  step "a ninth node (this tree's server) is kept out, the eight are not disturbed" ninth_kept_out
  for i in $(seq 1 8); do
    step "node $i replaced by this tree's server, the cluster stable again" replace_node "$i"
  done
  step "every record is there" gcheck verify 8
  step "nodes nine and ten join" join_two
  step "every record is there, masters on all ten nodes" gcheck verify 10
  for i in $(seq 1 10); do docker logs "aerospike-ce-xdr-limits-n$i" > "$OUT/grow-n$i.log" 2>&1; done
  if [[ $OK == 1 ]]; then
    DONE+=("a stock CE cluster of 8 replaced node by node and grown to 10")
  else
    FAILED+=(grow)
  fi
  [[ ${KEEP:-0} == 1 ]] || down
}

if [[ $WITH_STOCK == 1 || $WITH_GROW == 1 ]]; then
  if ! tools/build_ref.sh stock > "$OUT/build_ref_stock.log" 2>&1; then
    say "  FAIL  cannot build the stock CE image ($OUT/build_ref_stock.log)"
    FAILED+=(stock-image)
    WITH_STOCK=0
    WITH_GROW=0
  fi
fi

if [[ $WITH_STOCK == 1 ]]; then
  say "the control: Aerospike CE as published, on the same file"
  down
  refuses seeds "can't configure more than 8 mesh-seed-address-port entries"
  refuses namespaces "too many namespaces (max is 2)"
  refuses storage "Community Edition limit exceeded"
  got=$(stock none)
  if [[ $got == started ]]; then
    say "  ok    stock CE starts with 8 seeds, 2 namespaces and small files"
  else
    say "  FAIL  stock CE within its limits: $got"
    FAILED+=(stock-none)
  fi
  DONE+=("stock CE refuses the seeds, the namespaces and the storage")
  down
fi

if [[ $WITH_GROW == 1 ]]; then
  say "from a stock CE cluster of eight to ten nodes"
  grow
fi

say "nine nodes of this tree's server on $CONF"
down
if bed up -d --wait > "$OUT/up.log" 2>&1; then
  bed --profile test run --rm -T check limits > "$OUT/check.log" 2>&1 || FAILED+=(check)
  sed 's/^/  /' "$OUT/check.log"
else
  say "  FAIL  the nodes did not start:"
  tail -5 "$OUT/up.log"
  FAILED+=(start)
fi
for i in $(seq 1 9); do
  docker logs "aerospike-ce-xdr-limits-n$i" > "$OUT/n$i.log" 2>&1
  if grep -qE "SIGSEGV|SIGABRT|SIGBUS|stacktrace: frame|FAILED ASSERTION" "$OUT/n$i.log"; then
    say "  FAIL  node $i crashed ($OUT/n$i.log)"
    FAILED+=("crash-n$i")
  fi
done
[[ ${KEEP:-0} == 1 ]] || down

DONE=("$(grep -hE "^(nodes|namespaces|storage):" "$OUT/check.log" 2>/dev/null | sed -E 's/^nodes: ([0-9]+) in one cluster.*/\1 nodes/; s/^namespaces: ([0-9]+) .*/\1 namespaces/; s/^storage: ([0-9]+ GiB) .*/\1 of unique data per node/' | paste -sd, | sed 's/,/, /g')" "${DONE[@]}")
if [[ ${#FAILED[@]} -eq 0 ]]; then
  (IFS=';'; echo "limits: ${DONE[*]}" | sed 's/;/; /g') | tee "$OUT/result.txt"
  exit 0
fi
echo "limits: FAILED ${FAILED[*]} - $OUT" | tee "$OUT/result.txt"
exit 1
