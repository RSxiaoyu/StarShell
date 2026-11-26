#!/usr/bin/env bash
# StarShell: Cross-compile fileless-mapping patched glibc 2.39 (aarch64)
# Replaces file-backed PROT_EXEC mmap in elf/dl-load.c with anonymous mmap + pread + icache flush.
set -euo pipefail

GLIBC_VER="${GLIBC_VER:-2.39}"
OUT_DIR="${OUT_DIR:-$(pwd)/native/vendor/glibc-ohos-out}"
SRC_DIR="${SRC_DIR:-$(pwd)/native/vendor/glibc-${GLIBC_VER}}"

echo "[StarShell] Preparing glibc ${GLIBC_VER} fileless-mapping build -> ${OUT_DIR}"
mkdir -p "${OUT_DIR}"

if [[ ! -d "${SRC_DIR}" ]]; then
  echo "[StarShell] Clone glibc ${GLIBC_VER} first: git clone --depth 1 --branch release/${GLIBC_VER}/master https://sourceware.org/git/glibc.git ${SRC_DIR}"
  exit 0
fi

# Note: In elf/dl-load.c (_dl_map_segment), when __mmap(..., PROT_EXEC, MAP_FILE, fd, offset)
# fails with EACCES/EPERM on HarmonyOS (exec=no), fall back to:
#   1. mmap(hint, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
#   2. __pread64(fd, addr, filesz, offset)
#   3. __builtin___clear_cache(addr, addr + memsz)
#   4. mprotect(addr, memsz, prot)
echo "[StarShell] Ready to configure & build glibc ${GLIBC_VER} for aarch64-linux-gnu."
