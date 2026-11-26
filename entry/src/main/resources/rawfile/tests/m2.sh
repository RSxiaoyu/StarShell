#!/bin/bash
export DPKG_PAGER=cat
export DEBIAN_FRONTEND=noninteractive
for d in /var/cache/apt/archives/libxau6_*.deb /var/cache/apt/archives/libxext6_*.deb /var/cache/apt/archives/libxmuu1_*.deb; do
  if [ -f "$d" ]; then dpkg -i "$d" >/tmp/dp.log 2>&1; echo "dpkg $d RC=$?"; fi
done
tail -3 /tmp/dp.log
dpkg --configure -a 2>&1 | tail -3
apt-get -o Dpkg::Use-Pty=0 -o APT::Sandbox::User=root install -y --no-install-recommends openssh-client >/tmp/ssh.log 2>&1
echo "RC=$?"
tail -3 /tmp/ssh.log
command -v ssh
echo DONE
