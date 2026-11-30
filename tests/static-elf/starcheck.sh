#!/bin/bash
# StarShell pure-static-ELF fallback acceptance checklist.
#
# Runs *inside* the guest session (rootfs bash) on real hardware and prints a
# line-oriented report.  It is not shipped in the HAP: the device self-test hook
# (an EntryAbility/term-bridge scaffolding) is only added temporarily for
# acceptance builds -- see tests/static-elf/README.md.
export DEBIAN_FRONTEND=noninteractive
echo "SELFTEST_BEGIN pid=$$ $(date -Iseconds 2>/dev/null)"
echo '--- runtime'
grep -E '^(PRETTY_NAME|VERSION_ID)=' /etc/os-release 2>/dev/null
echo "uname=$(uname -m) bash=$BASH_VERSION shell_pid=$$"

echo '--- T0 guest identity / signal wiring'
/usr/local/bin/staticgate-go pidinfo; echo "pidinfo_rc=$?"
/usr/local/bin/staticgate-go sig | sed 's/^/  sig: /'; echo "sig_rc=$?"

echo '--- T1 static ldconfig (pure static ELF, no PT_INTERP)'
rm -f /etc/ld.so.cache
start=$(date +%s%N); /usr/sbin/ldconfig; rc=$?; end=$(date +%s%N)
echo "ldconfig_rc=$rc elapsed_ms=$(( (end - start) / 1000000 ))"
if [ -f /etc/ld.so.cache ]; then echo "cache_ok size=$(stat -c %s /etc/ld.so.cache 2>/dev/null)"; else echo cache_missing; fi
out=$(/usr/sbin/ldconfig -p 2>&1); prc=$?
echo "ldconfig_p_rc=$prc"
printf '%s\n' "$out" | head -n 2
echo "ldconfig_guest_libs=$(printf '%s\n' "$out" | grep -c '=> /usr/lib\|=> /lib')"
echo "ldconfig_leaks=$(printf '%s\n' "$out" | grep -c 'ld-musl\|/data/storage\|/home/xiaoyu')"

echo '--- T1b dpkg --configure libc-bin'
dpkg --configure libc-bin >/tmp/dpkgcfg.log 2>&1; rc=$?
echo "dpkg_configure_rc=$rc"
head -n 3 /tmp/dpkgcfg.log | sed 's/^/  dpkg_out: /'
dpkg --configure -a >/tmp/dpkgcfg2.log 2>&1; echo "dpkg_configure_all_rc=$?"
echo "dpkg_status=$(dpkg -s libc-bin 2>/dev/null | grep -c '^Status: install ok installed')"

echo '--- T1c apt-get install -y vim'
if command -v vim >/dev/null 2>&1; then
  echo 'apt_skipped=vim already installed'; apt_rc=0
else
  start=$(date +%s%N); apt-get install -y vim >/tmp/aptvim.log 2>&1; apt_rc=$?; end=$(date +%s%N)
  if [ $apt_rc -ne 0 ] && grep -q 'Unable to locate package' /tmp/aptvim.log; then
    apt-get update >/tmp/aptupdate.log 2>&1; echo "apt_update_rc=$?"
    start=$(date +%s%N); apt-get install -y vim >/tmp/aptvim.log 2>&1; apt_rc=$?; end=$(date +%s%N)
  fi
  echo "apt_rc=$apt_rc elapsed_ms=$(( (end - start) / 1000000 ))"
  tail -n 3 /tmp/aptvim.log | sed 's/^/  apt_out: /'
fi
echo "vim_version=$(vim --version 2>&1 | head -n 1)"
vim --version >/dev/null 2>&1; echo "vim_rc=$?"

echo '--- T2 static Go probe: 3 consecutive stress rounds'
for round in 1 2 3; do
  echo "go_round${round}_start $(date -Iseconds)"
  start=$(date +%s%N); timeout 240 /usr/local/bin/staticgate-go >/tmp/go$round.log 2>&1; rc=$?; end=$(date +%s%N)
  echo "go_round$round rc=$rc elapsed_ms=$(( (end - start) / 1000000 )) $(grep -E 'GO_STRESS_DONE|GO_STATIC_FAIL|GO_SIGNAL_OK|GO_SIGNAL_TIMEOUT' /tmp/go$round.log | tail -n 4 | tr '\n' '|')"
done
echo '--- T2 exec static -> dynamic (/usr/bin/true back to native loader)'
for round in 1 2 3; do
  /usr/local/bin/staticgate-go exec >/tmp/goexec$round.log 2>&1; rc=$?
  echo "go_exec_round$round rc=$rc $(head -n 1 /tmp/goexec$round.log)"
done

echo '--- T3 dynamic baseline (must stay native)'
start=$(date +%s%N); for i in $(seq 1 20); do /bin/true; done; end=$(date +%s%N)
echo "dynamic_20_exec_ms=$(( (end - start) / 1000000 ))"
/bin/ls -l /usr/sbin/ldconfig; echo "ls_rc=$?"
start=$(date +%s%N); bash /usr/local/bin/e2e_journey.sh >/tmp/e2e.log 2>&1; rc=$?; end=$(date +%s%N)
echo "e2e_rc=$rc elapsed_ms=$(( (end - start) / 1000000 )) $(grep -E 'E2E_JOURNEY_END' /tmp/e2e.log | tail -n 1)"
echo "musl_maps=$(grep -c 'ld-musl' /proc/self/maps)"
echo 'SELFTEST_END'
exit 0
