#!/usr/bin/env bash
# Runs inside the packaging builder container (see build_packages.sh):
#   /repo      this repository (read-only)
#   /pristine  Aerospike CE source at tag $SERVER_VERSION, with submodules (read-only)
#   /out       package output directory
#
# Builds the patched server and the daemon from scratch and packages them
# (both versioned <SERVER_VERSION>-<REVISION>, e.g. 8.1.2.5-1) as
#   aerospike-ce-xdr-server   patched asd (replaces aerospike-server-community)
#   aerospike-ce-xdr          the replication daemon + systemd unit
set -euo pipefail

: "${RELEASE:?}" "${SERVER_VERSION:?}" "${REVISION:?}" "${DISTRO:?}" "${FAMILY:?}"
PV=$SERVER_VERSION-$REVISION   # package version (deb Version, rpm Version-Release)
HOST_UID=${HOST_UID:-0}
HOST_GID=${HOST_GID:-0}
JOBS=${JOBS:-$(nproc)}

W=/build
FILES=/repo/packaging/files
mkdir -p "$W" /out

log() { printf '[%s] %s\n' "$DISTRO" "$*"; }

#-------------------------------------------------------------------------------
# Server - pristine source + patches/ce-xdr.patch.
#

log "copying source"
cp -a /pristine "$W/src"
cd "$W/src"
git config --global --add safe.directory '*'
git apply --whitespace=nowarn /repo/patches/ce-xdr.patch
log "applied patches/ce-xdr.patch on $SERVER_VERSION ($(git rev-parse --short HEAD))"

# build/version reads /work/VERSION when present: report the plain upstream
# version (tools parse it) and the real source SHA; no build telemetry.
mkdir -p /work
echo "$SERVER_VERSION" > /work/VERSION
printf '{"sha":"%s"}\n' "$(git rev-parse HEAD)" > /work/EVENT
export AEROSPIKE_TELEMETRY=FALSE

# build/os_version only knows RHEL itself as "el"; the rpm builders are Alma.
MAKE_OS=()
[[ $FAMILY == rpm ]] && MAKE_OS=(OS="$DISTRO")

log "building server (make -j$JOBS) - log: $W/server-build.log"
if ! make -j"$JOBS" EDITION=community "${MAKE_OS[@]}" > "$W/server-build.log" 2>&1; then
  grep -E ": error|Error [0-9]" "$W/server-build.log" | head -30 || true
  tail -30 "$W/server-build.log"
  exit 1
fi

ASD=$W/src/target/Linux-$(uname -m)/bin/asd
[[ -x $ASD ]] || { echo "asd not built"; exit 1; }

#-------------------------------------------------------------------------------
# Daemon.
#

log "building daemon"
cp -a /repo/daemon "$W/daemon"
rm -rf "$W/daemon/build"
make -C "$W/daemon" -j"$JOBS" VERSION="$PV" > "$W/daemon-build.log" 2>&1 ||
  { cat "$W/daemon-build.log"; exit 1; }
DAEMON=$W/daemon/build/aerospike-ce-xdr
strip --strip-debug "$DAEMON"
"$DAEMON" --version

#-------------------------------------------------------------------------------
# Staging trees (same layout as upstream pkg/deb + pkg/rpm).
#

S=$W/stage-server
D=$W/stage-daemon
SRC=$W/src
OPT=$S/opt/aerospike

install -d "$S/usr/bin" "$S/etc/aerospike/sample" "$S/usr/lib/systemd/system" \
  "$S/etc/systemd/system/aerospike.service.d" "$OPT/doc" "$OPT/data" "$OPT/smd" \
  "$OPT/output" "$OPT/usr/udf/lua" "$OPT/schema" "$OPT/bin"

install -pm 755 "$ASD" "$S/usr/bin/asd"
install -pm 755 "$SRC/tools/bin/asd-coldstart" "$S/usr/bin/asd-coldstart"
install -pm 755 "$SRC/as/etc/irqbalance-ban.sh" "$S/etc/aerospike/irqbalance-ban.sh"
install -pm 644 "$SRC/as/etc/aerospike.conf" "$S/etc/aerospike/aerospike.conf"
install -pm 644 "$SRC/as/etc/README.sample.conf.md" "$S/etc/aerospike/sample/README.md"
install -pm 644 "$SRC/as/etc/aerospike_ssd.conf" "$S/etc/aerospike/sample/aerospike_ssd.conf"
install -pm 644 "$FILES/aerospike_ce_xdr.conf" "$S/etc/aerospike/sample/aerospike_ce_xdr.conf"
install -p -D -m 644 "$SRC/as/etc/aerospike.service" "$S/usr/lib/systemd/system/aerospike.service"
install -p -D -m 644 "$SRC/as/etc/aerospike-server.tmpfiles" "$S/etc/tmpfiles.d/aerospike.conf"
install -p -D -m 644 "$SRC/as/etc/aerospike-server.sysconfig" "$S/etc/sysconfig/aerospike"
cat >> "$S/etc/sysconfig/aerospike" <<'EOF'

# aerospike-ce-xdr: change-ring entries per XDR namespace (28 bytes each;
# default 4194304) and digests per recovery-scan page (default 200000).
#CE_XDR_RING_ENTRIES=4194304
#CE_XDR_SCAN_MAX=200000
EOF
install -pm 644 "$SRC"/as/etc/aerospike.service.d/* "$S/etc/systemd/system/aerospike.service.d/"
install -pm 644 "$SRC/LICENSE" "$OPT/doc/LICENSE"
install -pm 644 "$SRC/LICENSE-AGPL" "$SRC/LICENSE-APACHE" "$OPT/doc/"
install -pm 644 /repo/patches/ce-xdr.patch "$OPT/doc/ce-xdr.patch"
install -pm 644 "$SRC/as/opt/schema/aerospike_config_schema.json" "$OPT/schema/"
install -pm 755 "$SRC/tools/memacct/asparsemem" "$OPT/bin/"

install -d "$D/usr/bin" "$D/etc/aerospike-ce-xdr" "$D/usr/lib/systemd/system" \
  "$D/usr/share/doc/aerospike-ce-xdr/monitoring"
install -pm 755 "$DAEMON" "$D/usr/bin/aerospike-ce-xdr"
install -pm 644 "$FILES/aerospike-ce-xdr.conf" "$D/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf"
install -pm 644 "$FILES/aerospike-ce-xdr.service" "$D/usr/lib/systemd/system/aerospike-ce-xdr.service"
install -pm 644 /repo/README.md "$D/usr/share/doc/aerospike-ce-xdr/README.md"
install -pm 644 /repo/README.ko.md "$D/usr/share/doc/aerospike-ce-xdr/README.ko.md"
install -pm 644 /repo/monitoring/alerts.yml /repo/monitoring/prometheus.yml \
  /repo/monitoring/grafana-dashboard.json "$D/usr/share/doc/aerospike-ce-xdr/monitoring/"

#-------------------------------------------------------------------------------
# Package.
#

ARCH_U=$(uname -m) # x86_64 | aarch64
OUT_SERVER=aerospike-ce-xdr-server-$PV-$DISTRO
OUT_DAEMON=aerospike-ce-xdr-$PV-$DISTRO
URL=https://github.com/dancal/aerospike_ce_xdr
MAINT="aerospike-ce-xdr <$URL>"

if [[ $FAMILY == deb ]]; then
  DARCH=$(dpkg --print-architecture)

  # dpkg-shlibdeps wants a debian/control next to the binaries.
  shlibdeps() { # <stage> <binary>
    mkdir -p "$1/debian" && : > "$1/debian/control"
    (cd "$1" && dpkg-shlibdeps -O "$2" | sed 's/^shlibs:Depends=//')
    rm -rf "$1/debian"
  }
  SDEPS=$(shlibdeps "$S" usr/bin/asd)
  DDEPS=$(shlibdeps "$D" usr/bin/aerospike-ce-xdr)
  [[ -n $SDEPS && -n $DDEPS ]] || { echo "dpkg-shlibdeps failed"; exit 1; }

  install -d "$S/DEBIAN" "$D/DEBIAN"
  cat > "$S/DEBIAN/control" <<EOF
Package: aerospike-ce-xdr-server
Version: $PV
Section: database
Priority: optional
Architecture: $DARCH
Depends: $SDEPS
Provides: aerospike-server-community (= $SERVER_VERSION)
Conflicts: aerospike-server-community, aerospike-server-enterprise, aerospike-server-federal
Replaces: aerospike-server-community
Recommends: aerospike-ce-xdr (= $PV)
Installed-Size: $(du -sk --exclude=DEBIAN "$S" | cut -f1)
Maintainer: $MAINT
Homepage: $URL
Description: Aerospike CE $SERVER_VERSION server with the CE XDR patch
 Aerospike Community Edition $SERVER_VERSION built with patches/ce-xdr.patch
 (aerospike-ce-xdr $PV): change ring, bin-level LWW stamps, delete
 tombstones and the loopback control commands used by the aerospike-ce-xdr
 replication daemon. Namespaces without 'conflict-resolve-writes true'
 behave exactly like stock CE. The Community Edition's limits are raised:
 256 nodes in a cluster, 32 namespaces, no limit on a node's storage.
 Replaces aerospike-server-community.
EOF
  printf '%s\n' /etc/aerospike/aerospike.conf /etc/sysconfig/aerospike > "$S/DEBIAN/conffiles"
  install -pm 755 "$SRC/pkg/deb/postinst.server" "$S/DEBIAN/postinst"

  cat > "$D/DEBIAN/control" <<EOF
Package: aerospike-ce-xdr
Version: $PV
Section: database
Priority: optional
Architecture: $DARCH
Depends: $DDEPS
Recommends: aerospike-ce-xdr-server (= $PV)
Installed-Size: $(du -sk --exclude=DEBIAN "$D" | cut -f1)
Maintainer: $MAINT
Homepage: $URL
Description: Aerospike CE XDR - bidirectional cross-datacenter replication daemon
 Runs beside every node of an Aerospike CE cluster patched with
 aerospike-ce-xdr-server and replicates the namespace to the other DC
 (active-active, bin-level last-writer-wins, deletes via tombstones).
 Exposes Prometheus metrics on :9146/metrics.
EOF
  echo /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf > "$D/DEBIAN/conffiles"
  cat > "$D/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
# The (dynamic) service user is in this group: TLS keys root:aerospike-ce-xdr 0640.
if [ "$1" = configure ] && ! getent group aerospike-ce-xdr >/dev/null; then
  groupadd -r aerospike-ce-xdr || addgroup --system aerospike-ce-xdr
fi
if [ "$1" = configure ] && [ -d /run/systemd/system ]; then
  systemctl --system daemon-reload >/dev/null 2>&1 || true
  # Upgrade: restart a running daemon onto the new binary.
  if systemctl is-active --quiet aerospike-ce-xdr; then
    systemctl restart aerospike-ce-xdr || true
  elif [ -z "$2" ]; then
    echo "aerospike-ce-xdr: edit /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf, then"
    echo "  systemctl enable --now aerospike-ce-xdr"
  fi
fi
exit 0
EOF
  cat > "$D/DEBIAN/prerm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = remove ] && [ -d /run/systemd/system ]; then
  systemctl stop aerospike-ce-xdr >/dev/null 2>&1 || true
  systemctl disable aerospike-ce-xdr >/dev/null 2>&1 || true
fi
exit 0
EOF
  cat > "$D/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if [ -d /run/systemd/system ]; then
  systemctl --system daemon-reload >/dev/null 2>&1 || true
fi
exit 0
EOF
  chmod 755 "$D"/DEBIAN/postinst "$D"/DEBIAN/prerm "$D"/DEBIAN/postrm

  fakeroot dpkg-deb -Z xz --build "$S" "/out/$OUT_SERVER-$DARCH.deb"
  fakeroot dpkg-deb -Z xz --build "$D" "/out/$OUT_DAEMON-$DARCH.deb"
  OUTS=("/out/$OUT_SERVER-$DARCH.deb" "/out/$OUT_DAEMON-$DARCH.deb")

elif [[ $FAMILY == rpm ]]; then
  DIST=${DISTRO} # el9 ...
  TOP=$W/rpm
  mkdir -p "$TOP"/{BUILD,RPMS,SPECS}

  # %files lists from the staging trees.
  files() { # <stage> - everything but directories we don't own
    (cd "$1" && find . -type f -o -type l | sed 's|^\.||' | sort)
  }

  cat > "$TOP/SPECS/server.spec" <<EOF
Name: aerospike-ce-xdr-server
Version: $SERVER_VERSION
Release: $REVISION.$DIST
Summary: Aerospike CE $SERVER_VERSION server with the CE XDR patch
License: AGPL-3.0-only
URL: $URL
Provides: aerospike-server-community = $SERVER_VERSION
Conflicts: aerospike-server-community aerospike-server-enterprise aerospike-server-federal
Recommends: aerospike-ce-xdr = %{version}-%{release}
Requires(pre): /usr/sbin/useradd /usr/sbin/groupadd
%define _build_id_links none
%define __spec_install_post /usr/lib/rpm/brp-compress
%define debug_package %{nil}

%description
Aerospike Community Edition $SERVER_VERSION built with patches/ce-xdr.patch
(aerospike-ce-xdr $PV): change ring, bin-level LWW stamps, delete
tombstones and the loopback control commands used by the aerospike-ce-xdr
replication daemon. Namespaces without 'conflict-resolve-writes true'
behave exactly like stock CE. The Community Edition's limits are raised:
256 nodes in a cluster, 32 namespaces, no limit on a node's storage.

%install
cp -a $S/. %{buildroot}/

%pre
$(sed -n '/^%pre/,$p' "$SRC/pkg/rpm/server-spec-scripts" | sed 1d)

%post
/bin/systemctl --system daemon-reload &> /dev/null || :

%postun
/bin/systemctl --system daemon-reload &> /dev/null || :

%files
%defattr(-,root,root)
$(files "$S" | grep -v -e '^/opt/aerospike' -e '^/etc/aerospike/aerospike.conf$' \
  -e '^/etc/sysconfig/aerospike$' -e '^/etc/tmpfiles.d/aerospike.conf$')
%config(noreplace) /etc/aerospike/aerospike.conf
%config(noreplace) /etc/sysconfig/aerospike
%config /etc/tmpfiles.d/aerospike.conf
%dir /etc/aerospike
%dir /etc/aerospike/sample
%defattr(-,aerospike,aerospike)
/opt/aerospike
EOF

  cat > "$TOP/SPECS/daemon.spec" <<EOF
Name: aerospike-ce-xdr
Version: $SERVER_VERSION
Release: $REVISION.$DIST
Summary: Aerospike CE XDR - bidirectional cross-datacenter replication daemon
Requires(pre): /usr/sbin/groupadd
License: AGPL-3.0-only
URL: $URL
Recommends: aerospike-ce-xdr-server = %{version}-%{release}
%define _build_id_links none
%define debug_package %{nil}

%description
Runs beside every node of an Aerospike CE cluster patched with
aerospike-ce-xdr-server and replicates the namespace to the other DC
(active-active, bin-level last-writer-wins, deletes via tombstones).
Exposes Prometheus metrics on :9146/metrics.

%install
cp -a $D/. %{buildroot}/

%pre
# The (dynamic) service user is in this group: TLS keys root:aerospike-ce-xdr 0640.
getent group aerospike-ce-xdr > /dev/null || /usr/sbin/groupadd -r aerospike-ce-xdr

%post
/bin/systemctl --system daemon-reload &> /dev/null || :
if [ \$1 -gt 1 ] && /bin/systemctl is-active --quiet aerospike-ce-xdr; then
  /bin/systemctl restart aerospike-ce-xdr || :
fi

%preun
if [ \$1 -eq 0 ]; then
  /bin/systemctl stop aerospike-ce-xdr &> /dev/null || :
  /bin/systemctl disable aerospike-ce-xdr &> /dev/null || :
fi

%postun
/bin/systemctl --system daemon-reload &> /dev/null || :

%files
%defattr(-,root,root)
/usr/bin/aerospike-ce-xdr
/usr/lib/systemd/system/aerospike-ce-xdr.service
%dir /etc/aerospike-ce-xdr
%config(noreplace) /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf
%doc /usr/share/doc/aerospike-ce-xdr
EOF

  for spec in server daemon; do
    rpmbuild -bb --define "_topdir $TOP" "$TOP/SPECS/$spec.spec" > "$W/rpm-$spec.log" 2>&1 ||
      { cat "$W/rpm-$spec.log"; exit 1; }
  done
  RARCH=$ARCH_U
  cp "$TOP"/RPMS/*/aerospike-ce-xdr-server-*.rpm "/out/$OUT_SERVER.$RARCH.rpm"
  cp "$TOP"/RPMS/*/aerospike-ce-xdr-[0-9]*.rpm "/out/$OUT_DAEMON.$RARCH.rpm"
  OUTS=("/out/$OUT_SERVER.$RARCH.rpm" "/out/$OUT_DAEMON.$RARCH.rpm")
else
  echo "unknown FAMILY $FAMILY"; exit 1
fi

chown "$HOST_UID:$HOST_GID" "${OUTS[@]}"
for f in "${OUTS[@]}"; do
  log "built $(basename "$f") ($(du -h "$f" | cut -f1))"
done
