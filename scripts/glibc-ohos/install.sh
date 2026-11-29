#!/bin/bash
# Stage the freshly built glibc into the app's rawfile runtime, stripping debug info.
# Paths derive from this script's location or from environment variables.
#
#   GLIBC_VER              glibc version that was built     (default: 2.43)
#   STARSHELL_GLIBC_HOME   base dir for out                  (default: $HOME/ohos-glibc)
#   STARSHELL_GLIBC_OUT    build install staging dir        (default: $STARSHELL_GLIBC_HOME/out-$GLIBC_VER)
#   STARSHELL_GLIBC_DEST   destination dir                   (default: <repo>/entry/src/main/resources/rawfile/glibc)
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)

GLIBC_VER=${GLIBC_VER:-2.43}
OUT=${STARSHELL_GLIBC_OUT:-${STARSHELL_GLIBC_HOME:-$HOME/ohos-glibc}/out-$GLIBC_VER}
DEST=${STARSHELL_GLIBC_DEST:-$REPO_ROOT/entry/src/main/resources/rawfile/glibc}
STRIP=aarch64-linux-gnu-strip

[ -d "$OUT" ] || { echo "missing build output: $OUT (run scripts/glibc-ohos/build.sh first)" >&2; exit 1; }
mkdir -p "$DEST"

pick() { find "$OUT" -name "$1" -print -quit; }

copy_one() {
  local name="$1"
  local src
  src="$(pick "$name")"
  if [ -z "$src" ]; then echo "MISSING $name" >&2; exit 1; fi
  "$STRIP" --strip-unneeded "$src" -o "$DEST/$name"
  printf '%-24s %8d bytes  sha256=%s  <- %s\n' \
    "$name" "$(stat -c %s "$DEST/$name")" "$(sha256sum "$DEST/$name" | cut -d' ' -f1)" "$src"
}

copy_one libc.so.6
copy_one libm.so.6
copy_one libdl.so.2
copy_one libpthread.so.0
copy_one librt.so.1
copy_one libresolv.so.2
copy_one libnss_dns.so.2
copy_one libnss_files.so.2
copy_one ld-linux-aarch64.so.1

echo "=== version strings ==="
for f in libc.so.6 ld-linux-aarch64.so.1; do
  printf '%s: ' "$f"
  strings "$DEST/$f" | grep -m1 -E 'GNU C Library|ld.so .*GNU libc' || true
done
