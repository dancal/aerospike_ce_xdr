#!/usr/bin/env bash
# Build the patched CE server inside the builder container and refresh the runtime image.
# On first use, fetches Aerospike CE <VERSION> (commit packaging/server.commit) into
# temps/aerospike-server and applies patches/ce-xdr.patch on a local branch `ce-xdr`.
set -euo pipefail
cd "$(dirname "$0")"
SRC=temps/aerospike-server
. packaging/version.sh   # VERSION, packaging/server.commit

if [[ ! -d $SRC/.git ]]; then
  mkdir -p "$SRC"
  git -C "$SRC" init -q
  git -C "$SRC" fetch -q --depth 1 https://github.com/aerospike/aerospike-server.git "$SERVER_COMMIT"
  git -C "$SRC" -c advice.detachedHead=false checkout -q -b ce-xdr FETCH_HEAD
  git -C "$SRC" submodule update -q --init --recursive --depth 1 ||
    git -C "$SRC" submodule update -q --init --recursive
  git -C "$SRC" apply "$PWD/patches/ce-xdr.patch"
  echo "applied patches/ce-xdr.patch on CE $SERVER_VERSION (${SERVER_COMMIT:0:9})"
fi

docker image inspect aerospike-ce-xdr-builder:latest >/dev/null 2>&1 ||
  docker build -t aerospike-ce-xdr-builder:latest -f docker/builder.Dockerfile docker

# build/version reads /work/VERSION: report the plain CE version + real SHA.
mkdir -p logs docker/build/work
echo "$SERVER_VERSION" > docker/build/work/VERSION
printf '{"sha":"%s"}\n' "$SERVER_COMMIT" > docker/build/work/EVENT
docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp -e AEROSPIKE_TELEMETRY=FALSE \
  -v "$PWD/$SRC:/src" -v "$PWD/logs:/logs" -v "$PWD/docker/build/work:/work:ro" \
  aerospike-ce-xdr-builder:latest \
  bash -c 'make -j"$(nproc)" > /logs/build.log 2>&1' || { grep -E ": error" logs/build.log | head -20; exit 1; }
cp $SRC/target/Linux-x86_64/bin/asd docker/build/asd
(cd docker && docker build -q -t aerospike-ce-xdr-server:latest -f aerospike.Dockerfile . >/dev/null)
echo "server image aerospike-ce-xdr-server:latest rebuilt"
