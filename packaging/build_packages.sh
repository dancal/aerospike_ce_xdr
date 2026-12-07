#!/usr/bin/env bash
# Build release packages of the patched server + daemon in docker:
#
#   packaging/build_packages.sh [distro ...]      (default: ubuntu24.04)
#   packaging/build_packages.sh all
#
# distros: ubuntu22.04 ubuntu24.04 debian12 el9   (host arch)
# Output:  dist/<VERSION>/*.deb|*.rpm + SHA256SUMS
#
# Versions: VERSION holds the Aerospike CE version the release is built from
# (= the release version, tag v<VERSION>); an optional "-N" suffix is the
# package revision for re-releases on the same server version (default 1).
# The server is always built from a pristine checkout of packaging/server.commit
# plus patches/ce-xdr.patch (never from temps/aerospike-server).
#
# env: JOBS (default nproc), SRC_CACHE (pristine checkout), OUT_DIR
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
. packaging/version.sh

SRC_CACHE=${SRC_CACHE:-$ROOT/temps/pkg-src/aerospike-server-$SERVER_VERSION}
OUT_DIR=${OUT_DIR:-$ROOT/dist/$RELEASE}
JOBS=${JOBS:-$(nproc)}
ALL=(ubuntu22.04 ubuntu24.04 debian12 el9)

distro_base() {
  case $1 in
    ubuntu22.04) echo "ubuntu:22.04 deb" ;;
    ubuntu24.04) echo "ubuntu:24.04 deb" ;;
    debian12)    echo "debian:bookworm deb" ;;
    debian13)    echo "debian:trixie deb" ;;
    el9)         echo "almalinux:9 rpm" ;;
    *) return 1 ;;
  esac
}

targets=("$@")
[[ ${#targets[@]} -eq 0 ]] && targets=(ubuntu24.04)
[[ ${targets[0]} == all ]] && targets=("${ALL[@]}")
for t in "${targets[@]}"; do
  distro_base "$t" >/dev/null || { echo "unknown distro $t (known: ${ALL[*]} debian13)"; exit 2; }
done

# Pristine upstream source at the pinned commit (with submodules) - fetched once.
if [[ ! -d $SRC_CACHE/.git ]]; then
  echo "fetching aerospike-server $SERVER_VERSION ($SERVER_COMMIT) into $SRC_CACHE"
  mkdir -p "$SRC_CACHE"
  git -C "$SRC_CACHE" init -q
  git -C "$SRC_CACHE" fetch -q --depth 1 https://github.com/aerospike/aerospike-server.git "$SERVER_COMMIT"
  git -C "$SRC_CACHE" -c advice.detachedHead=false checkout -q FETCH_HEAD
  git -C "$SRC_CACHE" submodule update -q --init --recursive --depth 1 ||
    git -C "$SRC_CACHE" submodule update -q --init --recursive
fi
[[ $(git -C "$SRC_CACHE" rev-parse HEAD) == "$SERVER_COMMIT" ]] ||
  { echo "$SRC_CACHE is not at $SERVER_COMMIT - remove it to re-fetch"; exit 1; }
if [[ -n $(git -C "$SRC_CACHE" status --porcelain --ignore-submodules=none) ]]; then
  echo "$SRC_CACHE is not pristine - remove it to re-fetch"; exit 1
fi
git -C "$SRC_CACHE" apply --check "$ROOT/patches/ce-xdr.patch" ||
  { echo "patches/ce-xdr.patch does not apply to $SERVER_VERSION"; exit 1; }

mkdir -p "$OUT_DIR"
echo "aerospike-ce-xdr $RELEASE (CE $SERVER_VERSION ${SERVER_COMMIT:0:9}, package revision $REVISION) -> $OUT_DIR: ${targets[*]}"

for t in "${targets[@]}"; do
  read -r base family < <(distro_base "$t")
  image=aerospike-ce-xdr-pkg-builder:$t
  echo "== $t ($base) =="
  docker build -q -t "$image" --build-arg BASE="$base" --build-arg FAMILY="$family" \
    -f packaging/builder.Dockerfile packaging >/dev/null
  rm -f "$OUT_DIR"/*-"$t"[-.]*
  docker run --rm --name "aerospike-ce-xdr-pkg-$t-$$" \
    -e RELEASE="$RELEASE" -e SERVER_VERSION="$SERVER_VERSION" -e REVISION="$REVISION" \
    -e DISTRO="$t" -e FAMILY="$family" -e JOBS="$JOBS" \
    -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
    -v "$ROOT:/repo:ro" -v "$SRC_CACHE:/pristine:ro" -v "$OUT_DIR:/out" \
    "$image" bash /repo/packaging/build_in_container.sh
done

(cd "$OUT_DIR" && sha256sum -- *.deb *.rpm 2>/dev/null > SHA256SUMS || true)
echo "packages in $OUT_DIR:"
ls -l "$OUT_DIR"
