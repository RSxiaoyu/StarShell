#!/bin/bash
export DPKG_PAGER=cat
export DEBIAN_FRONTEND=noninteractive
rm -rf /tmp/gitx /tmp/gitmod.deb
mkdir -p /tmp/gitx
dpkg-deb -R /var/cache/apt/archives/git_*.deb /tmp/gitx >/dev/null 2>&1
echo "R=$?"
rm -rf /tmp/gitx/usr/share/git-core/contrib/hooks /tmp/gitx/usr/share/doc/git/contrib/hooks
dpkg-deb -b /tmp/gitx /tmp/gitmod.deb >/tmp/b.log 2>&1
echo "B=$?"
tail -2 /tmp/b.log
dpkg -i /tmp/gitmod.deb >/tmp/gm2.log 2>&1
echo "I=$?"
tail -4 /tmp/gm2.log
command -v git
git --version 2>&1 | head -1
echo DONE
