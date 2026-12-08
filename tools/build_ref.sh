#!/usr/bin/env bash
# Images of another version of this project - what the upgrade and rollback
# scenarios (tests/upgrade/) start from or go back to:
#
#   tools/build_ref.sh prev         the release before this one (the commit before
#                                   VERSION last changed)
#   tools/build_ref.sh <git ref>    any commit / tag of this repository
#       -> aerospike-ce-xdr-server:ref-<its VERSION>, aerospike-ce-xdr-daemon:ref-<its VERSION>,
#          temps/ref/<its VERSION>/tree (its configuration and compose files)
#   tools/build_ref.sh stock        Aerospike CE as published (packaging/server.commit,
#                                   no patch) -> aerospike-ce-xdr-server:stock
#
# The last line printed is the name: "<VERSION of the ref>" or "stock". Images
# are kept and reused while the ref still names the same commit. The server is
# built from a pristine checkout (temps/pkg-src, fetched once per CE version).
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
WHAT=${1:?usage: tools/build_ref.sh prev|stock|<git ref>}

log() { echo "build_ref: $*" >&2; }

label_of() { docker image inspect -f '{{index .Config.Labels "ce-xdr.ref"}}' "$1" 2>/dev/null || true; }

pristine() { # <CE version> <commit> -> directory of the pristine checkout
  local dir=$ROOT/temps/pkg-src/aerospike-server-$1
  if [[ ! -d $dir/.git ]]; then
    log "fetching aerospike-server $1 ($2)"
    mkdir -p "$dir"
    git -C "$dir" init -q
    git -C "$dir" fetch -q --depth 1 https://github.com/aerospike/aerospike-server.git "$2"
    git -C "$dir" -c advice.detachedHead=false checkout -q FETCH_HEAD
    git -C "$dir" submodule update -q --init --recursive --depth 1 ||
      git -C "$dir" submodule update -q --init --recursive
  fi
  [[ $(git -C "$dir" rev-parse HEAD) == "$2" ]] || { log "$dir is not at $2 - remove it to re-fetch"; exit 1; }
  echo "$dir"
}

build_server() { # <work dir> <CE version> <commit> <patch or ""> <image tag> <label>
  local work=$1 version=$2 commit=$3 patch=$4 tag=$5 label=$6 src
  src=$(pristine "$version" "$commit")
  rm -rf "$work/src" "$work/ctx"
  mkdir -p "$work/src" "$work/ctx/build" "$work/meta" "$work/logs"
  cp -a "$src/." "$work/src/"
  if [[ -n $patch ]]; then
    git -C "$work/src" apply "$patch"
  fi
  docker image inspect aerospike-ce-xdr-builder:latest >/dev/null 2>&1 ||
    docker build -q -t aerospike-ce-xdr-builder:latest -f docker/builder.Dockerfile docker >/dev/null
  echo "$version" > "$work/meta/VERSION"
  printf '{"sha":"%s"}\n' "$commit" > "$work/meta/EVENT"
  log "building the server for $tag (a few minutes, log: $work/logs/build.log)"
  docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp -e AEROSPIKE_TELEMETRY=FALSE \
    -v "$work/src:/src" -v "$work/logs:/logs" -v "$work/meta:/work:ro" \
    aerospike-ce-xdr-builder:latest \
    bash -c 'make -j"$(nproc)" > /logs/build.log 2>&1' ||
    { grep -E ": error" "$work/logs/build.log" | head -20 >&2; exit 1; }
  cp "$work/src/target/Linux-x86_64/bin/asd" "$work/ctx/build/asd"
  docker build -q -t "$tag" --label "ce-xdr.ref=$label" -f docker/aerospike.Dockerfile "$work/ctx" >/dev/null
  rm -rf "$work/src" "$work/ctx"     # the image is the result
}

if [[ $WHAT == stock ]]; then
  . packaging/version.sh
  tag=aerospike-ce-xdr-server:stock
  label="stock-$SERVER_COMMIT"
  if [[ $(label_of "$tag") != "$label" ]]; then
    build_server "$ROOT/temps/ref/stock" "$SERVER_VERSION" "$SERVER_COMMIT" "" "$tag" "$label"
  fi
  log "$tag = Aerospike CE $SERVER_VERSION (${SERVER_COMMIT:0:9}), unpatched"
  echo stock
  exit 0
fi

if [[ $WHAT == prev ]]; then
  WHAT="$(git log -n1 --format=%H -- VERSION)^"
fi
sha=$(git rev-parse --verify -q "$WHAT^{commit}") || { log "unknown git ref $WHAT"; exit 2; }
name=$(git show "$sha:VERSION" | tr -d '[:space:]')
[[ $name =~ ^[0-9][0-9A-Za-z.-]*$ ]] || { log "bad VERSION '$name' at $sha"; exit 2; }
work=$ROOT/temps/ref/$name
tree=$work/tree

# Its tree: configuration, compose files, daemon sources.
if [[ $(cat "$work/.sha" 2>/dev/null) != "$sha" ]]; then
  rm -rf "$tree"
  mkdir -p "$tree"
  git archive "$sha" | tar -x -C "$tree"
  echo "$sha" > "$work/.sha"
fi
# The test beds' link secrets are not in git - the ones of this tree do.
if [[ -d config/tls && -d $tree/config ]]; then
  mkdir -p "$tree/config/tls"
  cp -a config/tls/. "$tree/config/tls/"
fi

stag=aerospike-ce-xdr-server:ref-$name
dtag=aerospike-ce-xdr-daemon:ref-$name
if [[ $(label_of "$stag") != "$sha" ]]; then
  ref_version=${name%%-*}
  ref_commit=$(tr -d '[:space:]' < "$tree/packaging/server.commit")
  build_server "$work" "$ref_version" "$ref_commit" "$tree/patches/ce-xdr.patch" "$stag" "$sha"
fi
if [[ $(label_of "$dtag") != "$sha" ]]; then
  log "building the daemon for $dtag"
  docker build -q -t "$dtag" --label "ce-xdr.ref=$sha" -f "$tree/docker/daemon.Dockerfile" "$tree" >/dev/null
fi
log "$stag, $dtag = this repository at ${sha:0:9} (VERSION $name), tree in temps/ref/$name/tree"
echo "$name"
