#!/bin/bash
# Copy the freshly built glibc into the app's staged runtime (rawfile/glibc), stripping debug info.
set -euo pipefail
OUT=/root/ohos-glibc/out-2.43
DEST=/mnt/d/Code/StarShell/entry/src/main/resources/rawfile/glibc
STRIP=aarch64-linux-gnu-strip

pick() { find "$OUT" -name "$1" -print -quit; }

copy_one() {
  local name="$1"
  local src
  src="$(pick "$name")"
  if [ -z "$src" ]; then echo "MISSING $name"; exit 1; fi
  "$STRIP" --strip-unneeded "$src" -o "$DEST/$name"
  printf '%-28s %8d bytes  <- %s\n' "$name" "$(stat -c %s "$DEST/$name")" "$src"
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
