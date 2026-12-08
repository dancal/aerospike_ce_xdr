#!/bin/bash
# aerospike-ce-xdr - a private CA and one certificate per DC for the peer
# links (mutual TLS). For test beds and as a template for production.
#
#   tools/gen_certs.sh [out-dir] [dc ...]      (default: config/tls dc1 dc2)
#
# Every certificate carries its DC name as DNS SAN (and CN) - the default
# tls-name the other side checks - and is valid for both TLS server and
# client use. Also makes a certificate signed by an unrelated CA ("rogue")
# for negative tests. Existing files are kept (delete the dir to regenerate).
#
# Production: keep ca.key offline; give each DC only <dc>.crt, <dc>.key and
# ca.crt. Readable by the daemon only (chmod 600, owner = daemon user).
set -euo pipefail

OUT=${1:-config/tls}
shift || true
DCS=("$@")
[ ${#DCS[@]} -gt 0 ] || DCS=(dc1 dc2)
DAYS=${DAYS:-3650}

mkdir -p "$OUT"
cd "$OUT"

ca() { # <name>
	[ -f "$1.crt" ] && return
	openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
		-keyout "$1.key" -out "$1.crt" -days "$DAYS" -subj "/CN=$1" \
		-addext "basicConstraints=critical,CA:TRUE" \
		-addext "keyUsage=critical,keyCertSign,cRLSign" 2>/dev/null
	chmod 600 "$1.key"
}

leaf() { # <name> <dns-name> <ca>
	[ -f "$1.crt" ] && return
	openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
		-keyout "$1.key" -out "$1.csr" -subj "/CN=$2" 2>/dev/null
	printf 'subjectAltName=DNS:%s\nbasicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\nextendedKeyUsage=serverAuth,clientAuth\n' "$2" > "$1.ext"
	openssl x509 -req -in "$1.csr" -CA "$3.crt" -CAkey "$3.key" -CAcreateserial \
		-out "$1.crt" -days "$DAYS" -extfile "$1.ext" 2>/dev/null
	rm -f "$1.csr" "$1.ext"
	chmod 600 "$1.key"
}

ca ca
for dc in "${DCS[@]}"; do
	leaf "$dc" "$dc" ca
done

# Negative tests: a certificate for dc1 from a CA nobody trusts.
ca rogue-ca
leaf rogue-dc1 dc1 rogue-ca

echo "certificates in $OUT: ca.crt ${DCS[*]/%/.crt} (+ rogue-dc1 for tests)"
