#!/bin/bash
set -euo pipefail
S=/home/xiaoyu/qemu-build/sysroot-fs
rm -rf "$S"
mkdir -p "$S/etc" "$S/usr/bin" "$S/usr/lib" "$S/tmp" "$S/tests"
printf 'STARSHELL_SYM:usr/bin' > "$S/bin.starshell_sym"
printf 'STARSHELL_SYM:usr/sbin' > "$S/sbin.starshell_sym"
printf 'STARSHELL_SYM:usr/lib' > "$S/lib.starshell_sym"
printf 'STARSHELL_SYM:usr/lib64' > "$S/lib64.starshell_sym"
printf '#!/bin/sh\n' > "$S/usr/bin/sh"
chmod 755 "$S/usr/bin/sh"
cp /mnt/d/Code/qemu-work/out/fs-test.elf "$S/tests/fs-test"
chmod 755 "$S/tests/fs-test"
ls -la "$S"
cat "$S/bin.starshell_sym"; echo