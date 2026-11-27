#!/bin/bash
# Build patched glibc 2.43 for the StarShell OHOS runtime (run inside WSL as root).
set -euo pipefail
SRC=/root/ohos-glibc/glibc-2.43
WORK=/root/ohos-glibc/work-2.43
OUT=/root/ohos-glibc/out-2.43
PATCHER=/mnt/d/Code/StarShell/scripts/glibc-ohos/apply_patches.py

mkdir -p "$WORK" "$OUT"
rm -rf "$WORK/src"
cp -a "$SRC" "$WORK/src"
python3 "$PATCHER" "$WORK/src"

if [ ! -f "$WORK/build/Makefile" ]; then
  mkdir -p "$WORK/build"
  cd "$WORK/build"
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
    --enable-bind-now
fi
cd "$WORK/build"
make -j"$(nproc)"
rm -rf "$OUT"
mkdir -p "$OUT"
make install DESTDIR="$OUT"
echo "=== installed artifacts ==="
find "$OUT" \( -name "libc.so.6" -o -name "ld-linux-aarch64.so.1" -o -name "libm.so.6" -o -name "libpthread.so.0" \) -printf "%p\n"
