#!/bin/bash
# StarShell static-svc-gate self-check (experiment exp/static-svc-rewrite).
# Runs inside the staged Ubuntu rootfs as a normal guest bash session.
export DEBIAN_FRONTEND=noninteractive
echo "SELFTEST_BEGIN pid=$$ $(date -Iseconds 2>/dev/null)"
echo "--- runtime"
grep -E '^(PRETTY_NAME|VERSION_ID)=' /etc/os-release 2>/dev/null
echo "uname=$(uname -m) bash=$BASH_VERSION"

echo "--- maps of a normal dynamic guest child, before any static exec"
head -n 60 /proc/self/maps
grep -E 'VmSize|VmPeak' /proc/self/status

echo "--- T1 static ldconfig (pure static / static-PIE, no PT_INTERP)"
test -f /etc/ld.so.cache && cp /etc/ld.so.cache /tmp/ld.so.cache.before
start=$(date +%s%N)
/usr/sbin/ldconfig
rc=$?
end=$(date +%s%N)
echo "ldconfig_rc=$rc elapsed_ms=$(( (end - start) / 1000000 ))"
if [ -f /etc/ld.so.cache ]; then echo "cache_ok size=$(stat -c %s /etc/ld.so.cache 2>/dev/null)"; else echo 'cache_missing'; fi
/usr/sbin/ldconfig -p 2>/dev/null | head -n 2
echo "ldconfig_p_rc=$?"

echo "--- T1b dpkg --configure libc-bin"
dpkg --configure libc-bin 2>&1
dpkg_configure_rc=$?
status=$(dpkg -s libc-bin 2>/dev/null | grep -c '^Status: install ok installed')
echo "dpkg_configure_rc=$dpkg_configure_rc libc_bin_installed=$status"
if [ $dpkg_configure_rc -ne 0 ] && [ "$status" = "1" ]; then echo 'dpkg_note=dpkg refuses --configure on an already-configured package (upstream behaviour); package state verified'; fi

echo "--- T1c apt-get install -y vim"
if command -v vim >/dev/null 2>&1; then
  echo 'apt_skipped=vim already installed by a previous run'
  apt_rc=0
else
  start=$(date +%s%N)
  apt-get install -y vim
  apt_rc=$?
  if [ $apt_rc -ne 0 ]; then
    echo "apt_first_rc=$apt_rc retrying after apt-get update"
    apt-get update >/tmp/aptupdate.log 2>&1; echo "aptupdate_rc=$?"
    apt-get install -y vim
    apt_rc=$?
  fi
  end=$(date +%s%N)
  echo "apt_rc=$apt_rc elapsed_ms=$(( (end - start) / 1000000 ))"
fi
vim --version 2>&1 | head -n 1
echo "vim_rc=$?"

echo "--- T2a minimal static asm probe (clone + child stack + gettid)"
start=$(date +%s%N)
STARSHELL_STATIC_GATE_TRACE=1 STARSHELL_CRASH_DBG=1 /usr/local/bin/staticgate-asm
asm_rc=$?
end=$(date +%s%N)
echo "asm_rc=$asm_rc elapsed_ms=$(( (end - start) / 1000000 ))"

echo "--- T2-pre Go env/path diagnostic"
/usr/local/bin/staticgate-go env
echo "go_env_rc=$?"

echo "--- T2-bisect simple (200 sequential reads, one goroutine)"
GODEBUG=asyncpreemptoff=1 STARSHELL_STATIC_GATE_TRACE=1 STARSHELL_CRASH_DBG=1 /usr/local/bin/staticgate-go simple
echo "simple_rc=$?"
echo "--- T2-bisect busy (8 CPU goroutines, thread creation)"
/usr/local/bin/staticgate-go busy
echo "busy_rc=$?"
echo "--- T2-bisect pid (8 goroutines x 2000 getpid, concurrent gate)"
/usr/local/bin/staticgate-go pid
echo "pid_rc=$?"
echo "--- T2-bisect goro (8 goroutines x 50 reads)"
/usr/local/bin/staticgate-go goro
echo "goro_rc=$?"
echo "--- T2-bisect tmp (8 goroutines x 50 temp-file round trips)"
/usr/local/bin/staticgate-go tmp
echo "tmp_rc=$?"

echo "--- T2 static Go multi-goroutine binary"
start=$(date +%s%N)
GODEBUG=asyncpreemptoff=1 STARSHELL_CRASH_DBG=1 /usr/local/bin/staticgate-go &
go_pid=$!
sleep 8
if kill -0 $go_pid 2>/dev/null; then
  echo 'go_hung=1 sending SIGQUIT for goroutine dump'
  kill -QUIT $go_pid
  sleep 1
fi
wait $go_pid
go_rc=$?
end=$(date +%s%N)
echo "go_rc=$go_rc elapsed_ms=$(( (end - start) / 1000000 ))"

echo "--- T2b static -> dynamic execve through the gate"
STARSHELL_STATIC_GATE_TRACE=1 STARSHELL_CRASH_DBG=1 /usr/local/bin/staticgate-go exec
echo "go_exec_rc=$?"

echo "--- T3 dynamic path regression (must stay untouched)"
/bin/ls -l /usr/sbin/ldconfig
echo "ls_rc=$?"

echo "SELFTEST_END"
exit 0
