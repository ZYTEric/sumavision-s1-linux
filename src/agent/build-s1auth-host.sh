#!/bin/sh
set -e
export PATH=/usr/bin:/bin
cd /mnt/d/Project/S1/src/agent
gcc -O2 -Wall -Wextra -o /tmp/s1auth_x86 s1auth.c 2>&1 | head -20
echo "== selftest =="
/tmp/s1auth_x86 --selftest
echo "== dump (固定 token，验证算法) =="
/tmp/s1auth_x86 -u 2025240384072 -p testpass1234567 -i 10.40.84.154 -t abcdef0123456789abcdef0123456789abcdef0123 --dump
