#!/bin/bash
S=/home/xiaoyu/qemu-build/sysroot-fs
Q=/home/xiaoyu/qemu-build/build-host/qemu-aarch64
CMD="$Q -L $S $S/tests/fs-test /tmp/fstest"
echo "+ $CMD"
"$Q" -L "$S" "$S/tests/fs-test" /tmp/fstest
echo "exit=$?"
echo '--- sysroot state ---'
find "$S" -name '*.starshell_sym' -o -name 'fstest' | sort