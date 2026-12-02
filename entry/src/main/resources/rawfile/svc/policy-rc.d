#!/bin/sh
# Prevent dpkg/apt maintainer scripts from auto-starting daemons via invoke-rc.d.
# Users can start managed services explicitly with `systemctl start <service>`.
exit 101
