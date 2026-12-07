#!/usr/bin/env bash
# Pin the latest *published* Aerospike CE release:
#   VERSION               server version = release version (e.g. 8.1.2.5)
#   packaging/server.commit   upstream commit it is built from
#
# CE releases are published to aerospike-server master as "Publish CE vX to
# master". (Newer vX ship tags can exist before that, with submodule commits
# that are not public yet - those cannot be built.)
#
#   packaging/update_server.sh            show latest vs pinned
#   packaging/update_server.sh --apply    pin it (then rebase patches/ce-xdr.patch)
set -euo pipefail
cd "$(dirname "$0")/.."
URL=https://github.com/aerospike/aerospike-server.git

tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
git -C "$tmp" init -q
git -C "$tmp" fetch -q --depth 20 "$URL" master
line=$(git -C "$tmp" log --format='%H %s' FETCH_HEAD |
  grep -E ' Publish CE v[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+ to master' | head -1) ||
  { echo "no 'Publish CE vX to master' commit in the last 20 master commits"; exit 1; }
sha=${line%% *}
ver=$(sed -E 's/.*Publish CE v([0-9.]+) to master.*/\1/' <<< "$line")

cur=$(tr -d '[:space:]' < VERSION); cur=${cur%%-*}
cur_sha=$(tr -d '[:space:]' < packaging/server.commit)
echo "latest published CE: $ver ($sha)"
echo "pinned:              $cur ($cur_sha)"

if [[ $sha == "$cur_sha" ]]; then
  echo "up to date"; exit 0
fi
if [[ ${1:-} == --apply ]]; then
  echo "$ver" > VERSION
  echo "$sha" > packaging/server.commit
  echo "pinned $ver - now rebase patches/ce-xdr.patch onto it and re-run the tests"
else
  echo "newer CE available - run with --apply to pin it"
fi
