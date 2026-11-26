#!/bin/bash
set -euo pipefail
mkdir -p /root/ohos-glibc && cd /root/ohos-glibc
if [ ! -f glibc-2.39.tar.xz ]; then curl -fL --retry 3 -o glibc-2.39.tar.xz https://ftp.gnu.org/gnu/glibc/glibc-2.39.tar.xz; fi
if [ ! -d glibc-2.39 ]; then tar xf glibc-2.39.tar.xz; fi
echo "source ready: $(du -sh glibc-2.39 | cut -f1)"
