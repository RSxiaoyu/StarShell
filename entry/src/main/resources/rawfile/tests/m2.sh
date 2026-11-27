#!/bin/bash
export DPKG_PAGER=cat
export DEBIAN_FRONTEND=noninteractive
mkdir -p /usr/share/doc/libsasl2-2
/lib/x86_64 2>/dev/null
dpkg -i /var/cache/apt/archives/libsasl2-2_*.deb 2>&1 | tail -3
dpkg --configure -a 2>&1 | tail -3
dpkg -i /var/cache/apt/archives/libcurl3t64-gnutls_*.deb 2>&1 | tail -3
dpkg --configure -a 2>&1 | tail -3
dpkg -i /var/cache/apt/archives/git_*.deb 2>&1 | tail -4
command -v git
git --version 2>&1 | head -1
echo DONE
