#!/usr/bin/env bash
# One command to verify a change before it ships.
#
#   ./verify.sh                 standard: everything a code change needs (~30 min)
#   ./verify.sh quick           static checks, unit tests, build, limits, fast suite (~3 min)
#   ./verify.sh full            before a release: + sanitizers on the cluster bed,
#                               upgrade, storage compatibility, performance, packages (~75 min)
#   ./verify.sh soak --minutes 60     random faults for an hour, then the memory check
#   ./verify.sh asan upgrade    any stages, by name
#   ./verify.sh --list          the stages of every level
#
# Stages:
#   static        VERSION / CHANGELOG / patch consistency, scripts and compose files
#                 parse, every daemon directive is documented, the English and
#                 Korean documents have the same structure, tests collect
#   unit          daemon builds without warnings; unit tests and codec fuzzer under
#                 ASan/UBSan (daemon/tests); every sample / bed configuration loads
#   build         server (patch applied), daemon and test images from this tree
#   limits        beyond the Community Edition's limits: 9 nodes, 3 namespaces and
#                 4 TiB of files per node in one cluster; stock CE refuses the same
#                 configuration; in full: a stock CE cluster of 8 replaced node by
#                 node and grown to 10 (tests/limits/limits.sh)
#   single        whole suite on the single-node bed (incl. slow tests and chaos)
#   single-fast   ... without the slow tests
#   cluster       whole suite on the 3+3 node bed (incl. Prometheus rules)
#   cluster6      whole suite on the 6+6 node bed (docker-compose.cluster6.yml)
#   cluster10     whole suite on the 10+10 node bed, 3 namespaces - more nodes and
#                 namespaces than CE allows (docker-compose.cluster10.yml)
#   asan, tsan    suite + chaos with the daemons built with ASan/UBSan/LSan or TSan
#   asan-cluster, tsan-cluster    the same on the cluster bed
#   chaos         more rounds of random faults under the oracle, both beds
#   memory        daemon / server memory stays flat over identical cycles
#   upgrade       rolling upgrade from the previous release (and the last tag),
#                 under writes, old configuration kept (tests/upgrade/upgrade.sh)
#   storage       stock CE data adopted, XDR turned off and on, stock CE refuses
#                 an XDR namespace's file, the previous release's file read by
#                 this tree (tests/upgrade/storage.sh)
#   perf          run_performance.sh --quick, compared with the recent runs
#   packages      deb / rpm for every distro + install smoke test
#   soak          chaos rounds for --minutes on both beds, then memory
#
# Options: --seed N (chaos / scenarios; default random, printed), --minutes N (soak),
#          --from REF (upgrade from this git ref; repeatable), --keep (leave the last
#          bed up), --fail-fast
#
# Results: logs/verify/<stamp>/summary.txt and one directory of logs per stage.
# Exit 0 only if every stage passed. The test beds are recreated for every stage
# and left down at the end (the host is shared: nothing is published on host
# ports, every name starts with aerospike-ce-xdr).
set -uo pipefail
cd "$(dirname "$0")"
ROOT=$PWD
. packaging/version.sh

L_quick=(static unit build limits single-fast)
L_standard=(static unit build limits single cluster asan tsan chaos memory)
L_full=(static unit build limits single cluster cluster6 cluster10 asan tsan asan-cluster tsan-cluster chaos memory upgrade storage perf packages)
L_soak=(build soak)
ALL_STAGES=(static unit build limits single single-fast cluster cluster6 cluster10 asan tsan asan-cluster tsan-cluster chaos memory upgrade storage perf packages soak)

STAGES=() SEED="" MINUTES=30 FROM=() KEEP=0 FAIL_FAST=0 LEVEL=""
while [[ $# -gt 0 ]]; do
  case $1 in
    quick|standard|full|soak) LEVEL=$1; eval "STAGES+=(\"\${L_$1[@]}\")" ;;
    --seed) SEED=$2; shift ;;
    --minutes) MINUTES=$2; shift ;;
    --from) FROM+=("$2"); shift ;;
    --keep) KEEP=1 ;;
    --fail-fast) FAIL_FAST=1 ;;
    --list) for l in quick standard full soak; do eval "echo \"$l: \${L_$l[*]}\""; done; exit 0 ;;
    -h|--help) sed -n '2,49p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) if [[ " ${ALL_STAGES[*]} " == *" $1 "* ]]; then STAGES+=("$1"); else echo "unknown stage or option: $1 (--help)" >&2; exit 2; fi ;;
  esac
  shift
done
[[ ${#STAGES[@]} -eq 0 ]] && { LEVEL=standard; STAGES=("${L_standard[@]}"); }

# One run at a time: the beds are shared by name, and a run that ends takes
# them down - under another run's feet.
mkdir -p "$ROOT/logs/verify"
exec 9> "$ROOT/logs/verify/.lock"
if ! flock -n 9; then
  echo "another verify.sh is running on this tree (the beds are shared) - wait for it to end" >&2
  exit 2
fi

OUT=$ROOT/logs/verify/$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT"
SUMMARY=$OUT/summary.txt
DEV=aerospike-ce-xdr-devbuild:latest
CRASH='terminate called|Segmentation fault|SIGSEGV|SIGABRT|SIGBUS|stacktrace: frame|ERROR: AddressSanitizer|ERROR: LeakSanitizer|WARNING: ThreadSanitizer|runtime error:'

say() { echo "$*" | tee -a "$SUMMARY"; }
note() { NOTES+=("$*"); }   # a line under the stage's result

# -- helpers ---------------------------------------------------------------------

# The server tree holds exactly pristine CE + patches/ce-xdr.patch: both are
# written as git trees and compared. (Not `git diff HEAD | cmp`: that depends
# on the index - a fresh checkout has the patch's new files untracked - and
# on how long git abbreviates object names in that repository.)
REGEN='git -C temps/aerospike-server add -A -N . && git -C temps/aerospike-server diff HEAD > patches/ce-xdr.patch'
server_tree_is_patch() {
  local src=temps/aerospike-server tmp want have
  tmp=$(mktemp -d)
  want=$(export GIT_INDEX_FILE="$tmp/want"; git -C $src read-tree HEAD &&
         git -C $src apply --cached "$ROOT/patches/ce-xdr.patch" && git -C $src write-tree)
  have=$(export GIT_INDEX_FILE="$tmp/have"; git -C $src read-tree HEAD &&
         git -C $src add -A . && git -C $src write-tree)
  rm -rf "$tmp"
  [[ -n $want && $want == "$have" ]] && return 0
  echo "the server tree is not pristine CE + patches/ce-xdr.patch:"
  [[ -n $want && -n $have ]] && git -C $src diff --stat "$want" "$have" | tail -20
  echo "regenerate the patch: $REGEN"
  return 1
}

ensure_tools() {
  docker image inspect "$DEV" >/dev/null 2>&1 ||
    docker build -q -t "$DEV" -f docker/devbuild.Dockerfile docker >/dev/null
  docker image inspect aerospike-ce-xdr-nettools:latest >/dev/null 2>&1 ||
    docker build -q -t aerospike-ce-xdr-nettools:latest -f docker/nettools.Dockerfile docker >/dev/null
  tools/gen_test_keys.sh >/dev/null   # test-bed link secrets (kept if present)
}

# The daemon tool chain: the repository at /repo, the beds' link secrets where
# their configuration files expect them.
dev() {
  docker run --rm --name "aerospike-ce-xdr-verify-dev-$$-$RANDOM" -u "$(id -u):$(id -g)" \
    -v "$ROOT:/repo" -v "$ROOT/config/tls:/etc/aerospike-ce-xdr/tls:ro" -v "$OUT:/out" \
    -w /repo/daemon "$DEV" "$@"
}

beds_down() {
  docker compose -f docker-compose.yml --profile test down -v --remove-orphans -t 5 >/dev/null 2>&1
  docker compose -f docker-compose.cluster.yml --profile test --profile monitoring down -v --remove-orphans -t 5 >/dev/null 2>&1
  docker compose -f tests/limits/compose.yml --profile test --profile stock down -v --remove-orphans -t 5 >/dev/null 2>&1
}

# bed_up single|cluster|cluster6|cluster10 [override.yml]: a fresh bed; sets BED and COMPOSE.
bed_up() {
  beds_down
  BED=$1
  COMPOSE=(docker compose -f docker-compose.yml)
  local profile=() want=4 n
  if [[ $BED == cluster* ]]; then
    COMPOSE=(docker compose -f docker-compose.cluster.yml)
    profile=(--profile monitoring)
    want=12
    [[ $BED == cluster6 ]] && { COMPOSE+=(-f docker-compose.cluster6.yml); want=24; }
    [[ $BED == cluster10 ]] && { COMPOSE+=(-f docker-compose.cluster10.yml); want=40; }
  fi
  [[ -n ${2:-} ]] && COMPOSE+=(-f "$2")
  "${COMPOSE[@]}" "${profile[@]}" up -d --wait 2>&1 | grep -iE "error|unhealthy|exited" | head -5
  n=$("${COMPOSE[@]}" ps --status running -q | wc -l)
  [[ $n -ge $want ]] || { echo "the $BED bed did not start ($n containers running)"; return 1; }
}

# bed_pytest [VAR=value ...] [pytest arguments]: the suite in the current bed.
bed_pytest() {
  local env=(-e "EXPECT_VERSION=$RELEASE")
  [[ -n $SEED ]] && env+=(-e "CHAOS_SEED=$SEED")
  while [[ ${1:-} == *=* && ${1:-} != -* ]]; do env+=(-e "$1"); shift; done
  "${COMPOSE[@]}" --profile test run --rm -T "${env[@]}" tests \
    pytest -p no:cacheprovider -q -rfE --durations=5 "$@"
}

bed_services() { "${COMPOSE[@]}" config --services | grep "^$1-" | sort; }

# Logs of the bed's servers and daemons into the stage's directory; fails on
# anything only a crash or a sanitizer writes.
bed_logs() {
  local dir=$OUT/$STAGE/containers c bad=""
  mkdir -p "$dir"
  for c in $("${COMPOSE[@]}" ps -a --format '{{.Name}}' | grep -E -- '-(server|daemon)-'); do
    docker logs "$c" > "$dir/$c.log" 2>&1
    grep -qE "$CRASH" "$dir/$c.log" && bad+=" $c"
  done
  if [[ -n $bad ]]; then
    echo "crash / sanitizer output in the logs of:$bad"
    grep -hE "$CRASH" "$dir"/*.log | sort | uniq -c | sort -rn | head -10
    return 1
  fi
}

# After a sanitizer run: every daemon stops cleanly (SIGTERM, all threads
# joined - LeakSanitizer reports at exit) with status 0.
daemons_exit_clean() {
  local s c code rc=0
  "${COMPOSE[@]}" stop -t 90 $(bed_services daemon) >/dev/null 2>&1
  for c in $("${COMPOSE[@]}" ps -a --format '{{.Name}}' | grep -- '-daemon-'); do
    code=$(docker inspect -f '{{.State.ExitCode}}' "$c")
    [[ $code == 0 ]] || { echo "$c exited with status $code"; rc=1; }
  done
  return $rc
}

chaos_seeds() { grep -ho "chaos round [0-9/]*: seed [0-9]*" "$1" | awk '{print $5}' | tr '\n' ' '; }

# What a document has in every language: its headings (level and number) and, per
# section, how many code fence lines, table rows and list items there are. A
# section, a table row or a step added to one language and not to the other shows.
doc_shape() {
  awk '
    function flush() { print "  " fences + 0 " code fence lines, " rows + 0 " table rows, " items + 0 " list items"; fences = rows = items = 0 }
    /^[[:space:]]*```/ { fence = !fence; fences++; next }
    fence { next }
    /^#+ / { flush(); print $1, ($2 ~ /^[0-9.]+$/ ? $2 : "-"); next }
    /^[[:space:]]*\|/ { rows++; next }
    /^[[:space:]]*(- |[0-9]+\. )/ { items++ }
    END { flush() }' "$1"
}
same_shape() { diff <(doc_shape "$1") <(doc_shape "$2"); }

# A table row with another number of cells than the table's first row - usually
# a "|" that is not escaped inside a code span - is rendered cut off.
tables_ok() {
  awk '
    FNR == 1 { fence = 0; cells = 0 }
    /^[[:space:]]*```/ { fence = !fence; cells = 0; next }
    fence { next }
    /^[[:space:]]*\|/ {
      line = $0; gsub(/\\\|/, "", line); n = gsub(/\|/, "", line)
      if (!cells) cells = n
      else if (n != cells) { print FILENAME ":" FNR ": " n - 1 " cells in a table of " cells - 1; bad = 1 }
      next
    }
    { cells = 0 }
    END { exit bad }' "$@"
}

# -- stages ------------------------------------------------------------------------

stage_static() {
  local rc=0
  ck() { local what=$1; shift; if "$@" > "$OUT/$STAGE/ck.log" 2>&1; then echo "  ok    $what"; else echo "  FAIL  $what"; sed 's/^/        /' "$OUT/$STAGE/ck.log" | head -15; rc=1; fi; }

  ck "CHANGELOG.md has a section for $RELEASE" grep -q "^## $RELEASE\$" CHANGELOG.md
  ck "shell scripts parse" bash -c 'for f in *.sh tools/*.sh packaging/*.sh tests/upgrade/*.sh tests/limits/*.sh; do bash -n "$f" || exit 1; done'
  ck "compose files and overrides are valid" bash -c '
    docker compose -f docker-compose.yml config -q && docker compose -f docker-compose.cluster.yml config -q &&
    docker compose -f docker-compose.cluster.yml -f docker-compose.cluster6.yml config -q &&
    docker compose -f docker-compose.cluster.yml -f docker-compose.cluster10.yml config -q &&
    docker compose -f tests/limits/compose.yml --profile test --profile stock config -q &&
    for k in asan tsan; do
      docker compose -f docker-compose.yml -f tests/san/single-$k.yml config -q &&
      docker compose -f docker-compose.cluster.yml -f tests/san/cluster-$k.yml config -q || exit 1
    done'
  if [[ -d temps/aerospike-server/.git ]]; then
    ck "patches/ce-xdr.patch is exactly the server tree's change" server_tree_is_patch
  else
    echo "  skip  server tree not fetched yet (the build stage does it)"
  fi
  local cache=temps/pkg-src/aerospike-server-$SERVER_VERSION
  if [[ -d $cache/.git ]]; then
    ck "patch applies to pristine CE $SERVER_VERSION (${SERVER_COMMIT:0:9})" bash -c "[[ \$(git -C $cache rev-parse HEAD) == $SERVER_COMMIT ]] && git -C $cache apply --check '$ROOT/patches/ce-xdr.patch'"
  else
    echo "  skip  pristine CE $SERVER_VERSION not fetched yet (the packages / upgrade stages do it)"
  fi
  ck "every daemon directive is in README.md, README.ko.md and the packaged configuration" bash -c '
    bad=0
    for k in $(grep -o "key == \"[a-z-]*\"" daemon/src/config.cc | cut -d\" -f2 | sort -u); do
      for r in README.md README.ko.md; do
        grep -q -- "\`$k\`" $r || { echo "$r does not describe $k"; bad=1; }
      done
      grep -qE -- "^#?$k( |\$)" packaging/files/aerospike-ce-xdr.conf || { echo "packaging/files/aerospike-ce-xdr.conf lacks $k"; bad=1; }
    done
    exit $bad'
  ck "README and docs/DESIGN name this version, in English and in Korean" bash -c "
    for f in README.md README.ko.md docs/DESIGN.md docs/DESIGN.ko.md; do
      grep -q -- '$RELEASE' \$f || { echo \"\$f does not name $RELEASE\"; exit 1; }
    done"
  ck "README.md (English) and README.ko.md (Korean) have the same structure" same_shape README.md README.ko.md
  ck "docs/DESIGN.md (English) and docs/DESIGN.ko.md (Korean) have the same structure" same_shape docs/DESIGN.md docs/DESIGN.ko.md
  ck "tables in the documents are well-formed" tables_ok README.md README.ko.md docs/DESIGN.md docs/DESIGN.ko.md CHANGELOG.md
  if docker image inspect aerospike-ce-xdr-tests:latest >/dev/null 2>&1; then
    ck "tests and tools parse, the suite collects" docker run --rm --name "aerospike-ce-xdr-verify-collect-$$" \
      -u "$(id -u):$(id -g)" -e PYTHONDONTWRITEBYTECODE=1 -v "$ROOT:/repo:ro" -w /repo/tests aerospike-ce-xdr-tests:latest \
      sh -c 'python -c "import ast,sys; [ast.parse(open(f).read(), f) for f in sys.argv[1:]]" /repo/tools/*.py /repo/tests/*.py /repo/tests/limits/*.py && pytest -p no:cacheprovider --collect-only -q | tail -1'
    note "$(tail -1 "$OUT/$STAGE/ck.log")"
  else
    echo "  skip  test image not built yet (the build stage does it)"
  fi
  return $rc
}

stage_unit() {
  ensure_tools
  local seed=${SEED:-$(( (RANDOM << 15 | RANDOM) + 1 ))} rc=0 f
  # Every example in the packaged configuration, switched on.
  sed -E 's/^#([a-z][a-z-]+ )/\1/' packaging/files/aerospike-ce-xdr.conf |
    sed 's#/etc/aerospike-ce-xdr/dc1-dc2.key#/etc/aerospike-ce-xdr/tls/dc1-dc2.key#' > "$OUT/$STAGE/packaged-all-on.conf"
  local confs="/out/$STAGE/packaged-all-on.conf"
  for f in config/dc*/aerospike-ce-xdr.conf config/cluster*/dc*/aerospike-ce-xdr.conf; do confs+=" /repo/$f"; done

  echo "== daemon builds without warnings"
  dev make -j"$(nproc)" WERROR=1 2>&1 | grep -E "error|warning|Error" | head -30
  [[ ${PIPESTATUS[0]} == 0 ]] || return 1
  echo "== unit tests + fuzzer (ASan / UBSan / LSan)"
  dev make -j"$(nproc)" check FUZZ_ROUNDS=20000 CONFIGS="$confs" 2>&1 | grep -vE '^g\+\+ |^  ok   ' || true
  [[ ${PIPESTATUS[0]} == 0 ]] || rc=1
  echo "== fuzzer, another seed ($seed)"
  dev env ASAN_OPTIONS=detect_leaks=1 ./build-check/codec_fuzz 20000 "$seed" || rc=1
  echo "== --check-config on the same files"
  for f in $confs; do dev ./build/aerospike-ce-xdr --check-config "$f" || rc=1; done
  note "fuzz seeds 12345, $seed"
  return $rc
}

stage_build() {
  ensure_tools
  ./build_server.sh || return 1
  docker compose --profile test build -q 2>&1 | tail -3
  local dv sv
  dv=$(docker run --rm --name "aerospike-ce-xdr-verify-ver-$$" --entrypoint /usr/bin/aerospike-ce-xdr aerospike-ce-xdr-daemon:latest --version)
  sv=$(docker run --rm --name "aerospike-ce-xdr-verify-ver-$$" --entrypoint /usr/bin/asd aerospike-ce-xdr-server:latest --version)
  echo "daemon image: $dv"
  echo "server image: $sv"
  [[ $dv == "aerospike-ce-xdr $RELEASE" ]] || { echo "the daemon image is not $RELEASE"; return 1; }
  [[ $sv == *"$SERVER_VERSION"* ]] || { echo "the server image is not CE $SERVER_VERSION"; return 1; }
  server_tree_is_patch || return 1
}

suite() { # <bed> [override] -- pytest arguments
  local bed=$1 override="" rc=0
  shift
  [[ ${1:-} != -- ]] && { override=$1; shift; }
  shift
  bed_up "$bed" "$override" || return 1
  bed_pytest "$@" 2>&1 | tee "$OUT/$STAGE/pytest-$bed.log" | grep -vE '^\s*$' | tail -25
  [[ ${PIPESTATUS[0]} == 0 ]] || rc=1
  note "$bed bed: $(grep -E '^[0-9]+ (passed|failed)|^=+ .*(passed|failed|error)' "$OUT/$STAGE/pytest-$bed.log" | tail -1 | tr -d '=')"
  local seeds
  seeds=$(chaos_seeds "$OUT/$STAGE/pytest-$bed.log")
  [[ -n $seeds ]] && note "$bed bed chaos seeds: $seeds"
  return $rc
}

stage_single()      { local rc=0; suite single -- -s || rc=1; bed_logs || rc=1; return $rc; }
stage_single_fast() { local rc=0; suite single -- -m "not slow" || rc=1; bed_logs || rc=1; return $rc; }
stage_cluster()     { local rc=0; suite cluster -- -s || rc=1; bed_logs || rc=1; return $rc; }
stage_cluster6()    { local rc=0; suite cluster6 -- -s || rc=1; bed_logs || rc=1; return $rc; }
stage_cluster10()   { local rc=0; suite cluster10 -- -s || rc=1; bed_logs || rc=1; return $rc; }

# The control on stock CE needs its image (a server build on first use): always
# before a release - with the way from a stock CE cluster of eight to ten
# nodes - otherwise when the image is already there.
stage_limits() {
  local rc=0 args=()
  if [[ $LEVEL == full ]]; then
    args=(--stock --grow)
  elif docker image inspect aerospike-ce-xdr-server:stock >/dev/null 2>&1; then
    args=(--stock)
  fi
  beds_down
  OUT="$OUT/$STAGE/run" tests/limits/limits.sh "${args[@]}" || rc=1
  note "$(cat "$OUT/$STAGE/run/result.txt" 2>/dev/null)"
  return $rc
}

sanitizer() { # asan|tsan single|cluster
  local kind=$1 bed=$2 rc=0
  ensure_tools
  echo "== daemon built with $kind"
  dev make -j"$(nproc)" SAN="$kind" 2>&1 | grep -E "error|Error" | head -20
  [[ ${PIPESTATUS[0]} == 0 ]] || return 1
  suite "$bed" "tests/san/$bed-$kind.yml" -- CHAOS_SECONDS=30 -s || rc=1
  echo "== daemons stop cleanly"
  daemons_exit_clean || rc=1
  bed_logs || rc=1
  return $rc
}

stage_asan()         { sanitizer asan single; }
stage_tsan()         { sanitizer tsan single; }
stage_asan_cluster() { sanitizer asan cluster; }
stage_tsan_cluster() { sanitizer tsan cluster; }

stage_chaos() {
  local rc=0
  suite single -- CHAOS_ROUNDS=3 -s test_zzz_chaos.py || rc=1
  bed_logs || rc=1
  suite cluster -- CHAOS_ROUNDS=3 -s test_zzz_chaos.py || rc=1
  bed_logs || rc=1
  return $rc
}

stage_memory() {
  local rc=0
  suite single -- MEM_CYCLES=6 -s test_zzz_memory.py || rc=1
  grep -h "^cycle " "$OUT/$STAGE/pytest-single.log" | sed -n '2p;$p' | while read -r l; do echo "  $l"; done
  note "$(grep -h "^cycle " "$OUT/$STAGE/pytest-single.log" | tail -1 | cut -c1-200)"
  bed_logs || rc=1
  return $rc
}

stage_upgrade() {
  local rc=0 refs=("${FROM[@]}") ref seen=" " name tag
  if [[ ${#refs[@]} -eq 0 ]]; then
    refs=(prev)
    tag=$(git describe --tags --abbrev=0 2>/dev/null) && refs+=("$tag")
  fi
  beds_down
  for ref in "${refs[@]}"; do
    name=$(tools/build_ref.sh "$ref" 2>/dev/null | tail -1) || { echo "cannot build $ref"; rc=1; continue; }
    [[ $seen == *" $name "* || $name == "$RELEASE" ]] && continue
    seen+="$name "
    OUT="$OUT/$STAGE/from-$name" SEED="${SEED:-}" tests/upgrade/upgrade.sh "$ref" || rc=1
    note "$(cat "$OUT/$STAGE/from-$name/result.txt" 2>/dev/null)"
  done
  return $rc
}

stage_storage() {
  local rc=0
  beds_down
  OUT="$OUT/$STAGE/run" SEED="${SEED:-}" tests/upgrade/storage.sh || rc=1
  note "$(cat "$OUT/$STAGE/run/result.txt" 2>/dev/null)"
  return $rc
}

stage_perf() {
  beds_down
  ./run_performance.sh --quick --fresh --label "verify-$RELEASE" 2>&1 | tail -25
  local rc=${PIPESTATUS[0]}
  docker compose down -t 5 >/dev/null 2>&1
  case $rc in
    0) return 0 ;;
    3) note "slower than every recent run by more than the threshold - see perf_results/"; return 1 ;;
    *) return 1 ;;
  esac
}

stage_packages() {
  packaging/build_packages.sh all 2>&1 | grep -vE '^\s*$' | tail -12
  [[ ${PIPESTATUS[0]} == 0 ]] || return 1
  packaging/smoke_test.sh all 2>&1 | grep -E "SMOKE|FAIL|error" | tail -12
  [[ ${PIPESTATUS[0]} == 0 ]] || return 1
  (cd "dist/$RELEASE" && sha256sum -c --quiet SHA256SUMS) || return 1
  note "$(ls "dist/$RELEASE" | grep -cE '\.(deb|rpm)$') packages in dist/$RELEASE"
}

stage_soak() {
  local rc=0 half=$((MINUTES * 60 / 2)) rs rc_
  rs=$((half / 75)); [[ $rs -lt 1 ]] && rs=1
  rc_=$((half / 110)); [[ $rc_ -lt 1 ]] && rc_=1
  echo "== $rs chaos rounds on the single-node bed, $rc_ on the cluster bed"
  suite single -- CHAOS_ROUNDS=$rs -s test_zzz_chaos.py || rc=1
  bed_logs || rc=1
  suite cluster -- CHAOS_ROUNDS=$rc_ -s test_zzz_chaos.py || rc=1
  bed_logs || rc=1
  echo "== memory"
  suite single -- MEM_CYCLES=10 -s test_zzz_memory.py || rc=1
  note "$(grep -h "^cycle " "$OUT/$STAGE/pytest-single.log" | tail -1 | cut -c1-200)"
  return $rc
}

# -- run -----------------------------------------------------------------------------

say "verify aerospike-ce-xdr $RELEASE (${LEVEL:-stages}: ${STAGES[*]}) - $(git rev-parse --short HEAD 2>/dev/null)$(git diff --quiet HEAD 2>/dev/null || echo ' + uncommitted changes') - $(date '+%F %T')"
say ""
FAILED=()
T_ALL=$SECONDS
for STAGE in "${STAGES[@]}"; do
  mkdir -p "$OUT/$STAGE"
  NOTES=()
  T0=$SECONDS
  echo "=== $STAGE"
  "stage_${STAGE//-/_}" > >(tee "$OUT/$STAGE/stage.log") 2>&1
  rc=$?
  sleep 0.2   # let tee finish
  dt=$((SECONDS - T0))
  if [[ $rc == 0 ]]; then
    say "$(printf '%-13s PASS  %4d s' "$STAGE" "$dt")"
  else
    say "$(printf '%-13s FAIL  %4d s   logs/verify/%s/%s/stage.log' "$STAGE" "$dt" "$(basename "$OUT")" "$STAGE")"
    FAILED+=("$STAGE")
  fi
  for n in "${NOTES[@]}"; do [[ -n $n ]] && say "              $n"; done
  [[ $rc != 0 && $FAIL_FAST == 1 ]] && break
done
[[ $KEEP == 1 ]] || beds_down
say ""
if [[ ${#FAILED[@]} -eq 0 ]]; then
  say "ALL PASSED in $(((SECONDS - T_ALL) / 60)) min - logs/verify/$(basename "$OUT")"
  exit 0
fi
say "FAILED: ${FAILED[*]} ($(((SECONDS - T_ALL) / 60)) min) - logs/verify/$(basename "$OUT")"
exit 1
