#!/bin/bash
# aerospike-ce-xdr - peer-link secrets for the docker test beds (config/tls,
# git-ignored; existing files are kept):
#   dc1-dc2.key, dc1-dc2.next.key   pre-shared keys (single-node bed: PSK mode,
#                                   the second one exercises key rotation)
#   ca.crt, dc1/dc2.crt|key, rogue-* certificates (cluster bed: certificate mode)
#
# Production: one key per DC pair - aerospike-ce-xdr --gen-key > <dc1>-<dc2>.key,
# the same file on every node of both DCs (chmod 640).
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=config/tls
mkdir -p "$OUT"
for k in dc1-dc2 dc1-dc2.next; do
	[ -f "$OUT/$k.key" ] || { openssl rand -hex 32 > "$OUT/$k.key"; chmod 600 "$OUT/$k.key"; }
done
tools/gen_certs.sh "$OUT" dc1 dc2 >/dev/null
echo "test-bed peer-link secrets in $OUT"
