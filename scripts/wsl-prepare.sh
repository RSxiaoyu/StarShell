#!/bin/bash
set -euo pipefail
echo "== pacman =="
pacman -Sy --needed --noconfirm make bison gawk python perl curl tar xz gzip sed grep diffutils file
echo "== versions =="
for t in make bison gawk python perl curl tar xz; do printf "%s: " "$t"; command -v "$t" || echo missing; done
aarch64-linux-gnu-gcc -v 2>&1 | tail -1
