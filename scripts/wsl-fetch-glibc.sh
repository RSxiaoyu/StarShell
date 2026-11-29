#!/bin/bash
# Fetch and verify the pristine glibc source tree used by scripts/glibc-ohos/build.sh.
#
#   GLIBC_VER               version to fetch        (default: 2.43)
#   STARSHELL_GLIBC_HOME    download/extract base   (default: $HOME/ohos-glibc)
#   STARSHELL_GLIBC_URL     tarball URL             (default: GNU mirror for $GLIBC_VER)
#   STARSHELL_GLIBC_SHA256  expected tarball SHA-256 (default: pinned for 2.43; required otherwise)
set -euo pipefail

GLIBC_VER=${GLIBC_VER:-2.43}
BASE=${STARSHELL_GLIBC_HOME:-$HOME/ohos-glibc}
TARBALL=glibc-$GLIBC_VER.tar.xz
URL=${STARSHELL_GLIBC_URL:-https://ftp.gnu.org/gnu/glibc/$TARBALL}

if [ -n "${STARSHELL_GLIBC_SHA256:-}" ]; then
  SHA256=$STARSHELL_GLIBC_SHA256
elif [ "$GLIBC_VER" = 2.43 ]; then
  SHA256=d9c86c6b5dbddb43a3e08270c5844fc5177d19442cf5b8df4be7c07cd5fa3831
else
  echo "no SHA-256 pinned for glibc $GLIBC_VER; set STARSHELL_GLIBC_SHA256" >&2
  exit 1
fi

mkdir -p "$BASE"
cd "$BASE"
if [ ! -f "$TARBALL" ]; then
  curl -fL --retry 3 -o "$TARBALL" "$URL"
fi
printf '%s  %s\n' "$SHA256" "$TARBALL" | sha256sum -c -
if [ ! -d "glibc-$GLIBC_VER" ]; then
  tar xf "$TARBALL"
fi
echo "source ready: $BASE/glibc-$GLIBC_VER ($(du -sh "glibc-$GLIBC_VER" | cut -f1))"
