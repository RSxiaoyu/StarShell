#!/bin/bash
# StarShell runtime e2e checks that need no external terminal driver.
# Run inside the guest (staged Ubuntu rootfs). Interactive ECHO/ICANON/VEOF
# cases are driven by the native SoftPTY probe; this script covers the
# filesystem/package invariants those cases depend on.
set -u
PASS=0
FAIL=0
check() {
  local name="$1"; shift
  if "$@" >/tmp/e2e-out.log 2>&1; then
    echo "PASS $name"
    PASS=$((PASS + 1))
  else
    echo "FAIL $name"
    tail -5 /tmp/e2e-out.log 2>/dev/null
    FAIL=$((FAIL + 1))
  fi
}
echo "E2E_JOURNEY_BEGIN"
check merged-bin test -L /bin
check merged-lib test -L /lib
check merged-sbin test -L /sbin
check bin-target [ "$(readlink /bin)" = "usr/bin" ]
check lib-target [ "$(readlink /lib)" = "usr/lib" ]
check no-visible-sidecars [ "$(ls -a / | grep -c starshell_sym)" = "0" ]
export STARSHELL_TTY_DBG=1
stty -a 2>&1 | head -20
stty -g 2>&1; echo G_RC:$?
unset STARSHELL_TTY_DBG
check stty-erase stty -a
check stty-erase-default [ "$(stty -a | grep -c 'erase = ^?')" = "1" ]
erase=$(stty -a | tr ';' '\n' | grep -o 'erase = [^;]*' | head -n1)
echo "STTY_ERASE=${erase}"
check dpkg-configure dpkg --configure -a
work=$(mktemp -d)
mkdir -p "$work/pkg/DEBIAN" "$work/pkg/usr/lib"
cat > "$work/pkg/DEBIAN/control" <<'EOF'
Package: starshell-e2e
Version: 1.0
Architecture: arm64
Maintainer: StarShell <e2e@starshell.local>
Description: merged-/usr packaging regression fixture
EOF
head -c 4096 /usr/lib/aarch64-linux-gnu/libm.so.6 > "$work/pkg/usr/lib/libstarshell-e2e.so"
check dpkg-deb-build dpkg-deb --build "$work/pkg" "$work/pkg.deb"
check dpkg-install dpkg -i "$work/pkg.deb"
check dpkg-remove dpkg -r starshell-e2e
rm -rf "$work"
echo "E2E_JOURNEY_END pass=$PASS fail=$FAIL"
[ "$FAIL" -eq 0 ]
