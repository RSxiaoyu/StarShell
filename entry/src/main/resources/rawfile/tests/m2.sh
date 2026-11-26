#!/bin/bash
PASS=0
FAIL=0
chk() {
  local name="$1"
  shift
  if bash -c "$*" >/dev/null 2>&1; then
    PASS=$((PASS+1))
  else
    FAIL=$((FAIL+1))
    echo "FAIL: $name"
  fi
}

echo "== M2 batch start =="
chk bash-version 'test ${BASH_VERSINFO[0]} -ge 5'
chk pipe 'echo hello | tr a-z A-Z | grep -q HELLO'
chk sed 'echo abc | sed s/b/X/ | grep -q aXc'
chk awk "echo 'a b' | awk '{print \$2}' | grep -q b"
chk find "find /usr/bin -maxdepth 1 -name bash | grep -q bash"
chk missing-file '! cat /tmp/definitely-missing 2>/dev/null'
chk git-version "git --version | grep -q 'git version'"
rm -rf /tmp/m2git
mkdir /tmp/m2git
cd /tmp/m2git
git init -q
git config user.email m2@example.com
git config user.name m2
echo hi > f.txt
git add f.txt
chk git-commit git commit -qm m2
chk git-log "git -C /tmp/m2git log --oneline | grep -q m2"
export DPKG_PAGER=cat
export DEBIAN_FRONTEND=noninteractive
apt-get -o Dpkg::Use-Pty=0 -o APT::Sandbox::User=root install -y --no-install-recommends adduser jq curl openssh-client >/tmp/m2apt.log 2>&1
echo "APT_RC=$?"
chk apt-jq-install jq --version
chk jq "echo '{\"a\":1}' | jq -r .a | grep -q 1"
chk ssh-version "ssh -V 2>&1 | grep -q OpenSSH"
rm -f /tmp/m2key /tmp/m2key.pub
chk ssh-keygen "ssh-keygen -t ed25519 -f /tmp/m2key -N '' -q"
chk ssh-key-file test -f /tmp/m2key
printf '#!/bin/bash\necho SHEBANG_OK\n' > /tmp/m2s.sh
chmod +x /tmp/m2s.sh
chk shebang "/tmp/m2s.sh | grep -q SHEBANG_OK"
chk curl-net "curl -sS -o /dev/null -w '%{http_code}' https://example.com | grep -q 200"
cd /
echo "== M2 RESULT pass=$PASS fail=$FAIL =="
