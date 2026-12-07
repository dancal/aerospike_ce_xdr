#!/usr/bin/env bash
# Build the patched CE server inside the builder container and refresh the runtime image.
# On first use, fetches Aerospike CE 8.1.2.5 into temps/aerospike-server and applies
# patches/ce-xdr.patch on a local branch `ce-xdr`.
set -euo pipefail
cd "$(dirname "$0")"
SRC=temps/aerospike-server
BASE_TAG=8.1.2.5

if [[ ! -d $SRC/.git ]]; then
  mkdir -p temps
  git clone --branch "$BASE_TAG" --depth 1 --recurse-submodules --shallow-submodules \
    https://github.com/aerospike/aerospike-server.git "$SRC"
  git -C "$SRC" checkout -b ce-xdr
  git -C "$SRC" apply "$PWD/patches/ce-xdr.patch"
  echo "applied patches/ce-xdr.patch on $BASE_TAG"
fi

docker image inspect aerospike-ce-xdr-builder:latest >/dev/null 2>&1 ||
  docker build -t aerospike-ce-xdr-builder:latest -f docker/builder.Dockerfile docker

mkdir -p logs docker/build
docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp \
  -v "$PWD/$SRC:/src" -v "$PWD/logs:/logs" aerospike-ce-xdr-builder:latest \
  bash -c 'make -j"$(nproc)" > /logs/build.log 2>&1' || { grep -E ": error" logs/build.log | head -20; exit 1; }
cp $SRC/target/Linux-x86_64/bin/asd docker/build/asd
(cd docker && docker build -q -t aerospike-ce-xdr-server:latest -f aerospike.Dockerfile . >/dev/null)
echo "server image aerospike-ce-xdr-server:latest rebuilt"
