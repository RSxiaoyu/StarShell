#!/bin/bash
# Build the patched glibc used by the StarShell OHOS runtime (run inside WSL/Linux).
# Every path is derived from this script's location or from environment variables;
# nothing is tied to /root, /mnt/d or any other machine-specific location.
#
#   GLIBC_VER              glibc version to build           (default: 2.43)
#   STARSHELL_GLIBC_HOME   base dir for src/work/out        (default: $HOME/ohos-glibc)
#   STARSHELL_GLIBC_SRC    pristine glibc source tree       (default: $STARSHELL_GLIBC_HOME/glibc-$GLIBC_VER)
#   STARSHELL_GLIBC_WORK   patched copy + build tree        (default: $STARSHELL_GLIBC_HOME/work-$GLIBC_VER)
#   STARSHELL_GLIBC_OUT    install staging dir              (default: $STARSHELL_GLIBC_HOME/out-$GLIBC_VER)
#   JOBS                   parallel make jobs               (default: nproc)
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)

GLIBC_VER=${GLIBC_VER:-2.43}
BASE=${STARSHELL_GLIBC_HOME:-$HOME/ohos-glibc}
SRC=${STARSHELL_GLIBC_SRC:-$BASE/glibc-$GLIBC_VER}
WORK=${STARSHELL_GLIBC_WORK:-$BASE/work-$GLIBC_VER}
OUT=${STARSHELL_GLIBC_OUT:-$BASE/out-$GLIBC_VER}
PATCHER=$REPO_ROOT/scripts/glibc-ohos/apply_patches.py
JOBS=${JOBS:-$(nproc)}

for d in "$SRC" "$WORK" "$OUT"; do
  case "$d" in
    /|"") echo "refusing unsafe path: '$d'" >&2; exit 1 ;;
  esac
done

[ -d "$SRC" ] || { echo "missing glibc source: $SRC (run scripts/wsl-fetch-glibc.sh or set STARSHELL_GLIBC_SRC)" >&2; exit 1; }
[ -f "$PATCHER" ] || { echo "missing patcher: $PATCHER" >&2; exit 1; }

mkdir -p "$WORK" "$OUT"
rm -rf "$WORK/src"
cp -a "$SRC" "$WORK/src"
python3 "$PATCHER" "$WORK/src"

if [ ! -f "$WORK/build/Makefile" ]; then
  mkdir -p "$WORK/build"
  ( cd "$WORK/build"
    env CC=aarch64-linux-gnu-gcc AR=aarch64-linux-gnu-ar RANLIB=aarch64-linux-gnu-ranlib \
      "$WORK/src/configure" \
      --host=aarch64-linux-gnu \
      --build=x86_64-pc-linux-gnu \
      --prefix=/usr \
      --disable-werror \
      --disable-profile \
      --without-selinux \
      --disable-nscd \
      --enable-kernel=5.10 \
      --enable-bind-now )
fi

make -C "$WORK/build" -j"$JOBS"
rm -rf "$OUT"
mkdir -p "$OUT"
make -C "$WORK/build" install DESTDIR="$OUT"

echo "=== installed artifacts ==="
find "$OUT" \( -name "libc.so.6" -o -name "ld-linux-aarch64.so.1" -o -name "libm.so.6" -o -name "libpthread.so.0" \) -printf "%p\n"
