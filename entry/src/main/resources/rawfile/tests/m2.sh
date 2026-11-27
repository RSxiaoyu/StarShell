#!/bin/bash
export DPKG_PAGER=cat
export DEBIAN_FRONTEND=noninteractive
for n in libsasl2-modules-db libsasl2-2 libcurl3t64-gnutls git; do
  d=$(ls /var/cache/apt/archives/${n}_*.deb 2>/dev/null | head -1)
  if [ -n "$d" ]; then dpkg -i "$d" >/tmp/x_$n.log 2>&1; echo "$n RC=$?"; tail -2 /tmp/x_$n.log; fi
done
dpkg --configure -a 2>&1 | tail -3
command -v git; git --version 2>&1 | head -1
echo DONE
