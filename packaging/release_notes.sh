#!/usr/bin/env bash
# Release notes (markdown) for the current VERSION.
set -euo pipefail
cd "$(dirname "$0")/.."
. packaging/version.sh
S=$SERVER_VERSION
P=$SERVER_VERSION-$REVISION
cat <<EOF
## aerospike-ce-xdr $RELEASE (Aerospike CE $S)

Bidirectional (active-active) XDR for Aerospike Community Edition $S
(upstream commit \`${SERVER_COMMIT:0:9}\` + \`patches/ce-xdr.patch\`):
bin-level last-writer-wins, replicated deletes (tombstones), multi-node
clusters (one daemon per node) and Prometheus metrics (\`:9146/metrics\`).

| Package | Contents |
|---|---|
| \`aerospike-ce-xdr-server-$P-<distro>\` | Aerospike CE $S \`asd\` with \`patches/ce-xdr.patch\`. Replaces \`aerospike-server-community\` (same files, same \`aerospike.service\`). Namespaces without \`conflict-resolve-writes true\` behave like stock CE. |
| \`aerospike-ce-xdr-$P-<distro>\` | The replication daemon, \`aerospike-ce-xdr.service\`, \`/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf\`, monitoring files in \`/usr/share/doc/aerospike-ce-xdr\`. |

Distros: ubuntu22.04, ubuntu24.04, debian12 (\`.deb\`), el9 (\`.rpm\`) - x86_64.
Verify downloads with \`sha256sum -c SHA256SUMS --ignore-missing\`.

### Install (every node of both DCs)

\`\`\`sh
# Debian / Ubuntu
sudo apt install ./aerospike-ce-xdr-server-$P-ubuntu24.04-amd64.deb \\
                 ./aerospike-ce-xdr-$P-ubuntu24.04-amd64.deb
# RHEL / Alma / Rocky 9
sudo dnf install ./aerospike-ce-xdr-server-$P-el9.x86_64.rpm \\
                 ./aerospike-ce-xdr-$P-el9.x86_64.rpm
\`\`\`

1. \`/etc/aerospike/aerospike.conf\` - add \`xdr { src-id N }\` (same on every node of a DC,
   different per DC) and \`conflict-resolve-writes true\` to the replicated namespace
   (example: \`/etc/aerospike/sample/aerospike_ce_xdr.conf\`), then \`systemctl restart aerospike\`.
2. \`/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf\` - \`dc-name\`, \`namespace\`, \`peer <remote-dc> host:3100,...\`.
3. \`systemctl enable --now aerospike-ce-xdr\`; open TCP 3100 between DCs; scrape :9146.

Upgrading an existing stock CE $S node: installing the server package swaps it in place
(\`apt\` removes \`aerospike-server-community\`; on el9 remove it first with \`dnf remove\` or use \`dnf swap\`).
Data files and \`aerospike.conf\` are kept.
EOF
