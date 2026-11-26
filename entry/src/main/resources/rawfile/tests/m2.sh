#!/bin/bash
export DPKG_PAGER=cat
export DEBIAN_FRONTEND=noninteractive
echo "== configure =="
dpkg --configure -a 2>&1 | tail -3
echo "== fix-broken =="
apt-get -o Dpkg::Use-Pty=0 -o APT::Sandbox::User=root -f install -y >/tmp/fix.log 2>&1
echo "FIX_RC=$?"
tail -3 /tmp/fix.log
echo "== install =="
apt-get -o Dpkg::Use-Pty=0 -o APT::Sandbox::User=root install -y --no-install-recommends jq curl openssh-client >/tmp/m2apt.log 2>&1
echo "RC=$?"
tail -5 /tmp/m2apt.log
echo X
