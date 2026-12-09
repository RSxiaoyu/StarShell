#!/bin/bash
set -u
chmod 755 /usr/local/bin/seccomp_scan_static /usr/local/bin/seccomp_scan_dyn /usr/local/bin/l1_l2_poc /usr/local/bin/e2e_journey.sh 2>/dev/null || true
echo "=== GUEST REGRESSION START ==="
echo "--- 0. env & binaries ---"
ls -la /data/storage/el1/bundle/libs/arm64/libterm_bridge.so /data/storage/el1/bundle/libs/arm64/libqemu_aarch64.so /data/storage/el1/bundle/libs/arm64/libss_probe.so 2>&1 || true
echo "--- 0b. L1 dlopen + L2 guest_base=0 PoC ---"
/usr/local/bin/l1_l2_poc 2>&1
echo "poc_rc=$?"
echo "--- 1. seccomp_scan_static (native rewrite) ---"
/usr/local/bin/seccomp_scan_static
echo "rc=$?"
echo "--- 2. seccomp_scan_dyn ---"
/usr/local/bin/seccomp_scan_dyn
echo "rc=$?"
echo "--- 3. tar -xzf ---"
TDIR=$(mktemp -d)
echo "starshell-tar-ok" > "$TDIR/hello.txt"
tar -czf "$TDIR/test.tar.gz" -C "$TDIR" hello.txt && mkdir -p "$TDIR/out" && tar -xzf "$TDIR/test.tar.gz" -C "$TDIR/out" && cat "$TDIR/out/hello.txt"
echo "tar_rc=$?"
rm -rf "$TDIR"
echo "--- 4. python3 ---"
timeout 10 python3 --version 2>&1 || true
echo "py_rc=$?"
echo "--- 5. node ---"
if command -v node >/dev/null 2>&1; then
  timeout 10 node -v 2>&1 && timeout 10 node -e "console.log('NODE_OK')" 2>&1 || true
  echo "node_rc=$?"
else
  echo "NODE_NOT_INSTALLED"
fi
echo "--- 6. sysbench baseline ---"
if command -v sysbench >/dev/null 2>&1; then
  sysbench cpu --threads=1 --time=5 run 2>&1 | grep -E "events per second|total time"
  sysbench cpu --threads=4 --time=5 run 2>&1 | grep -E "events per second|total time"
else
  echo "SYSBENCH_NOT_INSTALLED"
fi
echo "=== GUEST REGRESSION END ==="
