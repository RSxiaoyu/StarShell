#!/bin/bash
grep -aE 'dpkg|error|E:|Unpacking|Setting up' /tmp/gc.log | tail -12
echo DONE
