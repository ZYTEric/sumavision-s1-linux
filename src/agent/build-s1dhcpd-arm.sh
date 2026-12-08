#!/bin/sh
set -e
export PATH=/home/zyteric/linaro-toolchains/arm-unknown-linux-gnueabi-linaro_4.7.4-2013.12/bin:/usr/bin:/bin
SYS=/home/zyteric/S1-tools/uclibc-root
cd /mnt/d/Project/S1/src/agent
arm-unknown-linux-gnueabi-gcc --sysroot=$SYS -static -Os -s -Wall -o /tmp/s1dhcpd s1dhcpd.c 2>&1 | head -20
file /tmp/s1dhcpd
ls -l /tmp/s1dhcpd
