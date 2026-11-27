#!/usr/bin/env bash
# StarShell Termux-parity daily compatibility audit suite (< 60s).
# Usage: bash compat_audit.sh

set -u

REPORT="/tmp/starshell-compat-report.txt"
WORKDIR="/tmp/starshell-audit-$$"
mkdir -p "$WORKDIR"

cleanup() {
  rm -rf /tmp/starshell-audit-* 2>/dev/null || true
}
trap cleanup EXIT

: > "$REPORT"

PASS=0
FAIL=0
SKIP=0
TOTAL=0

# Time helper in ms (fallback to seconds * 1000)
now_ms() {
  local ms
  ms=$(date +%s%3N 2>/dev/null)
  if [[ "$ms" =~ ^[0-9]+$ ]]; then
    echo "$ms"
  else
    echo "$(( $(date +%s) * 1000 ))"
  fi
}

run_case() {
  local section="$1"
  local name="$2"
  local timeout_s="$3"
  local cmd="$4"

  TOTAL=$((TOTAL + 1))
  local t0 t1 elapsed rc
  local err_file="$WORKDIR/err.log"
  local out_file="$WORKDIR/out.log"
  t0=$(now_ms)

  if command -v timeout >/dev/null 2>&1; then
    timeout -k 1 "$timeout_s" bash -c "$cmd" >"$out_file" 2>"$err_file"
    rc=$?
  else
    bash -c "$cmd" >"$out_file" 2>"$err_file"
    rc=$?
  fi
  t1=$(now_ms)
  elapsed=$((t1 - t0))

  {
    echo "=== [$section] $name (rc=$rc, ${elapsed}ms) ==="
    cat "$out_file"
    if [ -s "$err_file" ]; then
      echo "--- stderr ---"
      cat "$err_file"
    fi
  } >> "$REPORT"

  if [ "$rc" -eq 0 ]; then
    PASS=$((PASS + 1))
    printf "%-4s | %-28s | %5dms | %s\n" "PASS" "$name" "$elapsed" "$section"
  elif [ "$rc" -eq 77 ]; then
    SKIP=$((SKIP + 1))
    local reason
    reason=$(head -n 1 "$err_file" 2>/dev/null | tr '\r\n' ' ')
    printf "%-4s | %-28s | %5dms | %s (%s)\n" "SKIP" "$name" "$elapsed" "$section" "${reason:-not installed}"
  else
    FAIL=$((FAIL + 1))
    local snippet
    snippet=$(tr '\r\n' ' ' < "$err_file" | head -c 120)
    [ -z "$snippet" ] && snippet=$(tr '\r\n' ' ' < "$out_file" | head -c 120)
    printf "%-4s | %-28s | %5dms | %s | rc=%d %s\n" "FAIL" "$name" "$elapsed" "$section" "$rc" "$snippet"
  fi
}

echo "StarShell Compat Audit ($(uname -m), $(date -Iseconds 2>/dev/null || date))"
echo "--------------------------------------------------------------------------"
printf "%-4s | %-28s | %7s | %s\n" "STAT" "CASE" "TIME" "DETAIL"
echo "--------------------------------------------------------------------------"

# ======================== Section A: POSIX / Shim ========================
run_case "A" "symlink-multihop-realpath" 5 "
  d='$WORKDIR/sym'; mkdir -p \"\$d/sub\"
  echo 'sym_ok' > \"\$d/sub/target.txt\"
  ln -s \"\$d/sub/target.txt\" \"\$d/link1\"
  ln -s link1 \"\$d/link2\"
  ln -s link2 \"\$d/link3\"
  [ \"\$(cat \"\$d/link3\")\" = 'sym_ok' ]
  rp=\$(realpath \"\$d/link3\")
  [ \"\$rp\" = \"\$d/sub/target.txt\" ]
"

run_case "A" "hardlink-inode-or-copy" 5 "
  d='$WORKDIR/hl'; mkdir -p \"\$d\"
  echo 'hl_ok' > \"\$d/a.txt\"
  ln \"\$d/a.txt\" \"\$d/b.txt\"
  [ \"\$(cat \"\$d/b.txt\")\" = 'hl_ok' ]
"

run_case "A" "atomic-rename-overwrite" 5 "
  d='$WORKDIR/ren'; mkdir -p \"\$d\"
  echo 'old' > \"\$d/dst.txt\"
  echo 'new' > \"\$d/src.txt\"
  mv -f \"\$d/src.txt\" \"\$d/dst.txt\"
  [ ! -e \"\$d/src.txt\" ] && [ \"\$(cat \"\$d/dst.txt\")\" = 'new' ]
"

run_case "A" "mkfifo-named-pipe" 5 "
  f='$WORKDIR/test.fifo'
  mkfifo \"\$f\"
  (echo 'fifo_ok' > \"\$f\") &
  wpid=\$!
  got=\$(cat \"\$f\")
  wait \"\$wpid\"
  [ \"\$got\" = 'fifo_ok' ]
"

run_case "A" "af-unix-socket-roundtrip" 5 "
  command -v python3 >/dev/null 2>&1 || { echo 'python3 missing' >&2; exit 77; }
  python3 -c '
import socket, threading
path = \"$WORKDIR/sock.unix\"
srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
srv.bind(path)
srv.listen(1)
def client():
    c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    c.connect(path)
    c.sendall(b\"ping\")
    assert c.recv(16) == b\"pong\"
    c.close()
t = threading.Thread(target=client); t.start()
conn, _ = srv.accept()
assert conn.recv(16) == b\"ping\"
conn.sendall(b\"pong\")
conn.close(); srv.close(); t.join()
'
"

run_case "A" "flock-contention" 5 "
  lf='$WORKDIR/lockfile'
  : > \"\$lf\"
  (
    exec 9>\"\$lf\"
    flock -x 9
    sleep 1
  ) &
  holder=\$!
  sleep 0.2
  if flock -n \"\$lf\" true 2>/dev/null; then
    wait \"\$holder\" || true
    echo 'flock failed to block' >&2
    exit 1
  fi
  wait \"\$holder\"
  flock -n \"\$lf\" true
"

run_case "A" "bash-process-subst" 5 "
  got=\$(cat <(echo 'proc_sub_ok'))
  [ \"\$got\" = 'proc_sub_ok' ]
"

run_case "A" "proc-self-exe" 5 "
  exe=\$(readlink /proc/self/exe)
  [ -n \"\$exe\" ] && [ -e \"\$exe\" ]
"

run_case "A" "sigpipe-and-sigint" 5 "
  yes ok | head -n 5 | grep -c '^ok$' | grep -q '^5$'
  python3 -c 'import signal,time; signal.signal(signal.SIGINT, signal.SIG_DFL); time.sleep(10)' &
  spid=\$!
  sleep 0.2
  kill -INT \"\$spid\"
  wait \"\$spid\" 2>/dev/null
  rc=\$?
  [ \"\$rc\" -ne 0 ]
"

run_case "A" "multithreading-python" 5 "
  command -v python3 >/dev/null 2>&1 || { echo 'python3 missing' >&2; exit 77; }
  python3 -c '
import threading
res = []
lock = threading.Lock()
def worker(i):
    with lock: res.append(i)
ts = [threading.Thread(target=worker, args=(i,)) for i in range(8)]
for t in ts: t.start()
for t in ts: t.join()
assert len(res) == 8
'
"

run_case "A" "ttyname-and-isatty" 5 "
  command -v python3 >/dev/null 2>&1 || { echo 'python3 missing' >&2; exit 77; }
  python3 -c '
import os, pty
m, s = pty.openpty()
assert os.isatty(s)
name = os.ttyname(s)
assert name and name.startswith(\"/dev/\")
os.close(m); os.close(s)
'
"

# ======================== Section B: Toolchain & Net ========================
run_case "B" "dpkg-apt-cache-status" 5 "
  command -v dpkg >/dev/null 2>&1 || { echo 'dpkg missing' >&2; exit 77; }
  dpkg --version >/dev/null
  if command -v apt-cache >/dev/null 2>&1; then
    apt-cache --version >/dev/null
  fi
"

run_case "B" "git-local-workflow" 8 "
  command -v git >/dev/null 2>&1 || { echo 'git missing' >&2; exit 77; }
  g='$WORKDIR/repo'; mkdir -p \"\$g\"; cd \"\$g\"
  git init -q
  git config user.email 'audit@starshell.local'
  git config user.name 'Audit'
  echo 'hello' > README.md
  git add README.md
  git commit -qm 'init'
  git checkout -qb feat
  echo 'v2' >> README.md
  git commit -qam 'feat'
  git log --oneline | grep -q 'feat'
"

run_case "B" "ssh-keygen-and-agent" 8 "
  command -v ssh-keygen >/dev/null 2>&1 || { echo 'ssh-keygen missing' >&2; exit 77; }
  command -v ssh-agent >/dev/null 2>&1 || { echo 'ssh-agent missing' >&2; exit 77; }
  kf='$WORKDIR/id_ed25519'
  ssh-keygen -t ed25519 -f \"\$kf\" -N '' -q
  eval \"\$(ssh-agent -s)\" >/dev/null
  trap 'ssh-agent -k >/dev/null 2>&1 || true' EXIT
  ssh-add \"\$kf\" >/dev/null 2>&1
  ssh-add -l | grep -q ED25519
"

run_case "B" "python3-venv-sqlite-ctypes" 12 "
  command -v python3 >/dev/null 2>&1 || { echo 'python3 missing' >&2; exit 77; }
  python3 -m venv --without-pip '$WORKDIR/venv'
  '$WORKDIR/venv/bin/python' -c '
import sqlite3, ctypes, subprocess
conn = sqlite3.connect(\":memory:\")
conn.execute(\"create table t(x int)\"); conn.execute(\"insert into t values(42)\")
assert conn.execute(\"select x from t\").fetchone()[0] == 42
libc = ctypes.CDLL(None)
assert libc.getpid() > 0
out = subprocess.check_output([\"echo\", \"sub_ok\"], text=True).strip()
assert out == \"sub_ok\"
'
"

run_case "B" "node-jit-http-npm" 12 "
  command -v node >/dev/null 2>&1 || { echo 'node missing' >&2; exit 77; }
  node -e '
const http = require(\"http\");
let sum = 0; for (let i = 0; i < 200000; i++) sum += (i * 3) & 0xff;
if (sum <= 0) process.exit(1);
const srv = http.createServer((req, res) => res.end(\"node_ok\"));
srv.listen(0, \"127.0.0.1\", () => {
  const port = srv.address().port;
  http.get(\"http://127.0.0.1:\" + port, (r) => {
    let body = \"\";
    r.on(\"data\", (c) => body += c);
    r.on(\"end\", () => { srv.close(); process.exit(body === \"node_ok\" ? 0 : 1); });
  }).on(\"error\", () => process.exit(1));
});
'
  if command -v npm >/dev/null 2>&1; then
    npm -v >/dev/null
  fi
"

run_case "B" "curl-https-dns" 10 "
  command -v curl >/dev/null 2>&1 || { echo 'curl missing' >&2; exit 77; }
  curl -fsSL --max-time 8 -o /dev/null https://mirrors.tuna.tsinghua.edu.cn/ubuntu-ports/ ||
  curl -fsSL --max-time 8 -o /dev/null https://example.com
"

run_case "B" "gcc-compile-and-dlopen" 10 "
  command -v gcc >/dev/null 2>&1 || { echo 'gcc not installed' >&2; exit 77; }
  cdir='$WORKDIR/cc'; mkdir -p \"\$cdir\"
  printf 'int starshell_add(int a, int b) { return a + b; }\n' > \"\$cdir/libt.c\"
  STARSHELL_CRASH_DBG=1 gcc -shared -fPIC \"\$cdir/libt.c\" -o \"\$cdir/libt.so\"
  printf '#include <dlfcn.h>\n#include <stdio.h>\nint main(void){void *h=dlopen(\"%s/libt.so\",2);int(*f)(int,int)=dlsym(h,\"starshell_add\");printf(\"%%d\\\\n\",f(19,23));return 0;}\n' \"\$cdir\" > \"\$cdir/main.c\"
  gcc \"\$cdir/main.c\" -ldl -o \"\$cdir/main\"
  [ \"\$(\"\$cdir/main\")\" = '42' ]
"

# ======================== Section C: Throughput ========================
run_case "C" "bench-100k-lines" 10 "
  t0=\$(date +%s%3N 2>/dev/null || echo 0)
  seq 1 100000 | wc -l | grep -q '^100000\$'
  t1=\$(date +%s%3N 2>/dev/null || echo 0)
  echo \"100k_lines_ms=\$((t1 - t0))\"
"

run_case "C" "bench-sha256-64mb-stream" 15 "
  t0=\$(date +%s%3N 2>/dev/null || echo 0)
  head -c 67108864 /dev/zero | sha256sum >/dev/null
  t1=\$(date +%s%3N 2>/dev/null || echo 0)
  dt=\$((t1 - t0))
  [ \"\$dt\" -le 0 ] && dt=1
  mbps=\$((64000 / dt))
  echo \"sha256_64mb_ms=\${dt} (~ \${mbps} MB/s)\"
"

echo "--------------------------------------------------------------------------"
SCORE=$(( PASS * 100 / (TOTAL > 0 ? TOTAL : 1) ))
echo "SUMMARY: PASS=$PASS FAIL=$FAIL SKIP=$SKIP TOTAL=$TOTAL SCORE=${SCORE}%"
echo "Full log: $REPORT"
