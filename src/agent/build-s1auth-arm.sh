#!/bin/sh
set -e
export PATH=/home/zyteric/linaro-toolchains/arm-unknown-linux-gnueabi-linaro_4.7.4-2013.12/bin:/usr/bin:/bin
SYS=/home/zyteric/S1-tools/uclibc-root
cd /mnt/d/Project/S1/src/agent
arm-unknown-linux-gnueabi-gcc --sysroot=$SYS -static -Os -s -o /tmp/s1auth s1auth.c 2>&1 | grep -v "unused" | head -10
echo "== file =="
file /tmp/s1auth
ls -l /tmp/s1auth
md5sum /tmp/s1auth
base64 -w0 /tmp/s1auth > /mnt/c/Users/ZYTEric/AppData/Local/Temp/s1auth.b64
echo "== b64 size =="
wc -c < /mnt/c/Users/ZYTEric/AppData/Local/Temp/s1auth.b64
