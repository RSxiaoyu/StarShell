#!/bin/bash
# StarShell exp/full-svc-rewrite self-check: M2 (execve errno, hardlink nlink, apt/dpkg, ssh-keygen)
# and M3 (python3 / gcc+dlopen / node) under STARSHELL_FULL_SVC_REWRITE=1.
export DEBIAN_FRONTEND=noninteractive
export STARSHELL_FULL_SVC_REWRITE=1
export STARSHELL_CRASH_DBG=1
echo "SELFTEST_BEGIN"
echo "--- exec errno passthrough"
sh -c 'exec /usr/local/bin/no-such-bin-abc' 2>&1; echo "probe_enoent_rc=$?"
printf 'echo probe-c-ran\n' > /tmp/probe-c; chmod +x /tmp/probe-c; sh -c '/tmp/probe-c'; echo "probe_enoexec_rc=$?"
start=$(date +%s%N)
apt-get install -y --no-install-recommends openssh-client python3 gcc libc6-dev nodejs >/tmp/apt.log 2>&1
echo "apt_install_rc=$? ms=$(( ($(date +%s%N) - start) / 1000000 ))"
echo "openssh_status=$(dpkg -s openssh-client 2>/dev/null | grep '^Status:')"
rm -f /tmp/test_key /tmp/test_key.pub
ssh-keygen -t ed25519 -N '' -f /tmp/test_key >/tmp/keygen.log 2>&1; echo "ssh_keygen_rc=$? key_mode=$(stat -c %a /tmp/test_key 2>&1) pub_mode=$(stat -c %a /tmp/test_key.pub 2>&1)"
echo "--- python3"
python3 -c 'import json,ssl,ctypes,sys; print("py_ok", sys.version.split()[0], json.dumps({"a":1}), ssl.OPENSSL_VERSION, ctypes.sizeof(ctypes.c_void_p))'; echo "python3_rc=$?"
echo "--- gcc + dlopen"
mkdir -p /tmp/m3; cd /tmp/m3
printf '#include <stdio.h>\nint main(void){ printf("gcc_hello_ok\\n"); return 0; }\n' > hello.c
gcc -O2 -o hello hello.c; echo "gcc_build_rc=$?"
./hello; echo "gcc_run_rc=$?"
printf 'int libx_answer(void){ return 42; }\n' > libx.c
printf '#include <dlfcn.h>\n#include <stdio.h>\nint main(void){ void *h = dlopen("./libx.so", RTLD_NOW); if (!h) return 1; int (*f)(void) = dlsym(h, "libx_answer"); printf("dlopen_ok %%d\\n", f ? f() : -1); return 0; }\n' > dlopen_main.c
gcc -shared -fPIC -o libx.so libx.c && gcc -O2 -o dlopen_main dlopen_main.c -ldl; echo "dlopen_build_rc=$?"
./dlopen_main; echo "dlopen_run_rc=$?"
echo "--- node"
node -v; echo "node_v_rc=$?"
node -e 'let s=0; for (let i=0;i<1000000;i++) s+=i; const f=(x)=>x*2; console.log("node_ok", s, f(21), process.arch)'; echo "node_run_rc=$?"
echo "SELFTEST_END"
exit 0
