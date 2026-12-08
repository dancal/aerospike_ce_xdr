#!/usr/bin/env bash
# Install the built packages into a clean container of the target distro and
# check they work: the patched asd starts with an XDR namespace, the daemon
# attaches to it and reports every partition as mastered on /metrics.
#
#   packaging/smoke_test.sh [distro ...]          (default: ubuntu24.04; 'all')
#
# env: OUT_DIR (default dist/<VERSION>)
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
. packaging/version.sh
OUT_DIR=${OUT_DIR:-$ROOT/dist/$RELEASE}

base_of() {
  case $1 in
    ubuntu22.04) echo ubuntu:22.04 ;;
    ubuntu24.04) echo ubuntu:24.04 ;;
    debian12)    echo debian:bookworm ;;
    debian13)    echo debian:trixie ;;
    el9)         echo almalinux:9 ;;
    *) return 1 ;;
  esac
}

targets=("$@")
[[ ${#targets[@]} -eq 0 ]] && targets=(ubuntu24.04)
[[ ${targets[0]} == all ]] && targets=(ubuntu22.04 ubuntu24.04 debian12 el9)

for t in "${targets[@]}"; do
  base=$(base_of "$t") || { echo "unknown distro $t"; exit 2; }
  ls "$OUT_DIR"/*-"$t"[-.]* >/dev/null 2>&1 || { echo "no packages for $t in $OUT_DIR"; exit 1; }
  echo "== smoke test $t ($base) =="
  docker run --rm --name "aerospike-ce-xdr-pkg-smoke-$t-$$" -e DISTRO="$t" \
    -e SV="$SERVER_VERSION" -e PV="$SERVER_VERSION-$REVISION" \
    -v "$OUT_DIR:/pkgs:ro" "$base" bash -euo pipefail -c '
    shopt -s nullglob
    debs=(/pkgs/*-"$DISTRO"-*.deb); rpms=(/pkgs/*-"$DISTRO".*.rpm)
    if (( ${#debs[@]} )); then
      apt-get update -qq
      DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
        "${debs[@]}" curl >/dev/null
      dpkg -l aerospike-ce-xdr-server aerospike-ce-xdr | tail -2
    else
      dnf install -y -q "${rpms[@]}" >/dev/null
      rpm -q aerospike-ce-xdr-server aerospike-ce-xdr
    fi

    asd --version | tee /tmp/v
    grep -qx "Aerospike Community Edition build $SV" /tmp/v
    aerospike-ce-xdr --version | tee /tmp/v
    grep -qx "aerospike-ce-xdr $PV" /tmp/v
    test -f /etc/aerospike/sample/aerospike_ce_xdr.conf
    test -f /usr/lib/systemd/system/aerospike-ce-xdr.service
    id aerospike >/dev/null
    getent group aerospike-ce-xdr >/dev/null   # TLS key group
    aerospike-ce-xdr --gen-key | grep -Eqx "[0-9a-f]{64}"

    # The shipped template refuses to start until configured.
    if aerospike-ce-xdr --config /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf 2>/tmp/e; then
      echo "unconfigured template started"; exit 1
    fi
    grep -q "dc-name and namespace are required" /tmp/e

    cat > /tmp/asd.conf <<EOF
service {
	proto-fd-max 1024
	cluster-name smoke
}
logging {
	file /tmp/asd.log {
		context any info
	}
}
network {
	service {
		address any
		port 3000
	}
	heartbeat {
		mode mesh
		port 3002
		interval 150
		timeout 10
	}
	fabric {
		port 3001
	}
}
xdr {
	src-id 1
}
namespace test {
	replication-factor 1
	default-ttl 0
	conflict-resolve-writes true
	storage-engine memory {
		data-size 1G
	}
}
EOF
    CE_XDR_RING_ENTRIES=65536 asd --config-file /tmp/asd.conf
    sed -e "s/^#dc-name .*/dc-name dc1/" -e "s/^#namespace .*/namespace test/" \
        -e "s/^#peer .*/peer dc2 127.0.0.1:3999/" \
        /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf > /tmp/xdr.conf
    aerospike-ce-xdr --config /tmp/xdr.conf > /tmp/xdr.log 2>&1 &

    ok=0
    for i in $(seq 1 60); do
      if curl -sf localhost:9146/metrics > /tmp/m 2>/dev/null &&
         grep -q "^aerospike_ce_xdr_master_partitions{.*} 4096$" /tmp/m; then
        ok=1; break
      fi
      sleep 1
    done
    if (( ! ok )); then
      echo "--- asd.log"; grep -iE "xdr|warn|crit" /tmp/asd.log | tail -20 || true
      echo "--- xdr.log"; tail -20 /tmp/xdr.log; exit 1
    fi
    grep -E "^aerospike_ce_xdr_(build_info|up|cluster_size|master_partitions)\{" /tmp/m
    grep -q "CE XDR enabled - src-id 1" /tmp/asd.log
    echo "SMOKE OK"
  '
done
