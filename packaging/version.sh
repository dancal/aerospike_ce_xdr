# Sourced by the packaging scripts: parse VERSION and packaging/server.commit.
#   VERSION = <CE version>[-<revision>]   e.g. 8.1.2.5  or  8.1.2.5-2
RELEASE=$(tr -d '[:space:]' < VERSION)
SERVER_VERSION=${RELEASE%%-*}
REVISION=1
[[ $RELEASE == *-* ]] && REVISION=${RELEASE#*-}
SERVER_COMMIT=$(tr -d '[:space:]' < packaging/server.commit)
if ! [[ $SERVER_VERSION =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ && $REVISION =~ ^[1-9][0-9]*$ ]]; then
  echo "bad VERSION '$RELEASE' (want w.x.y.z or w.x.y.z-N)" >&2; exit 2
fi
[[ $SERVER_COMMIT =~ ^[0-9a-f]{40}$ ]] || { echo "bad packaging/server.commit" >&2; exit 2; }
export RELEASE SERVER_VERSION REVISION SERVER_COMMIT
