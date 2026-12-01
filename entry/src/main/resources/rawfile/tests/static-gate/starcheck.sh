#!/bin/bash
# StarShell main regression: static svc-gate + glibc Single-Gate (openssh-client/useradd).
export DEBIAN_FRONTEND=noninteractive
export STARSHELL_CRASH_DBG=1
unset STARSHELL_FULL_SVC_REWRITE
echo "REGRESS_BEGIN mode=single-gate"
echo "--- static gate: ldconfig"
start=$(date +%s%N)
/usr/sbin/ldconfig; ld_rc=$?
echo "ldconfig_rc=$ld_rc ms=$(( ($(date +%s%N) - start) / 1000000 ))"
/usr/sbin/ldconfig -p 2>/dev/null | head -n 1
echo "--- static gate: Go binary"
for t in simple busy pid goro tmp; do
  start=$(date +%s%N)
  /usr/local/bin/staticgate-go $t >/tmp/go-$t.log 2>&1; rc=$?
  echo "go_$t rc=$rc ms=$(( ($(date +%s%N) - start) / 1000000 ))"
  tail -n 1 /tmp/go-$t.log
done
/usr/local/bin/staticgate-go exec >/tmp/go-exec.log 2>&1; echo "go_exec_rc=$?"
echo "--- hardlink nlink emulation (in-process)"
perl -e 'unlink "/tmp/hl-a","/tmp/hl-b"; open(my $f,">","/tmp/hl-a") or die; print $f "x"; close $f; link("/tmp/hl-a","/tmp/hl-b") or die "link: $!"; my @s=stat("/tmp/hl-a"); print "nlink_src=$s[3]\n"; unlink "/tmp/hl-a","/tmp/hl-b";' 2>&1
echo "--- repair dpkg state (sh postinst now works)"
dpkg --configure -a >/tmp/cfg.log 2>&1; echo "configure_all_rc=$?"; tail -n 5 /tmp/cfg.log
echo "openssh_status=$(dpkg -s openssh-client 2>/dev/null | grep '^Status:')"
echo "--- Single-Gate: fresh _ssh account through the real postinst (addgroup/useradd)"
sed -i '/^_ssh:/d' /etc/passwd /etc/group /etc/shadow /etc/gshadow 2>/dev/null
rm -f /etc/passwd.lock /etc/group.lock /etc/shadow.lock /etc/gshadow.lock /etc/passwd.1* 2>/dev/null
echo "group_before=$(getent group _ssh 2>&1) user_before=$(getent passwd _ssh 2>&1)"
start=$(date +%s%N)
/var/lib/dpkg/info/openssh-client.postinst configure >/tmp/postinst.log 2>&1; pi_rc=$?
echo "postinst_rc=$pi_rc ms=$(( ($(date +%s%N) - start) / 1000000 ))"
tail -n 8 /tmp/postinst.log
echo "group_after=$(getent group _ssh 2>&1)"
echo "--- apt-get install openssh-client (idempotent)"
apt-get install -y --no-install-recommends openssh-client >/tmp/apt.log 2>&1; echo "apt_install_rc=$?"
tail -n 4 /tmp/apt.log
echo "openssh_status_final=$(dpkg -s openssh-client 2>/dev/null | grep '^Status:')"
rm -f /tmp/test_key /tmp/test_key.pub
ssh-keygen -t ed25519 -N '' -f /tmp/test_key >/tmp/keygen.log 2>&1
echo "ssh_keygen_rc=$? key_mode=$(stat -c %a /tmp/test_key 2>&1) pub_mode=$(stat -c %a /tmp/test_key.pub 2>&1)"
echo "--- dynamic regression"
/bin/ls -l /usr/sbin/ldconfig; echo "ls_rc=$?"
/bin/echo hello; echo "echo_rc=$?"
python3 -c 'import json,ssl,ctypes; print("py_ok")' 2>&1; echo "python_rc=$?"
node -v 2>&1; echo "node_rc=$?"
echo "REGRESS_END"
exit 0
