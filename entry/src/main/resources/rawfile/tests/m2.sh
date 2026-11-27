#!/bin/bash
export DPKG_PAGER=cat
export DEBIAN_FRONTEND=noninteractive
rm -f /usr/share/git-core/contrib/hooks.starshell_sym /usr/share/git-core/contrib/*.dpkg-new /usr/share/git-core/contrib/*.dpkg-tmp 2>&1
ls -la /usr/share/git-core/contrib/ 2>&1 | head -5
dpkg -i /var/cache/apt/archives/git_*.deb >/tmp/g7.log 2>&1
echo "G=$?"
head -8 /tmp/g7.log
command -v git
git --version 2>&1 | head -1
echo DONE
