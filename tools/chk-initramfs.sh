#!/bin/sh
# 校验 v41-6：portal_ok 门禁 + 恢复日志 + 沿用前版
C=/home/zyteric/S1-clean/usr/initramfs_data.cpio
echo "portal_ok 函数: $(grep -a -c 'portal_ok() {' "$C")"
echo "portal unreachable 门禁: $(grep -a -c 'portal unreachable -> skip re-auth' "$C")"
echo "恢复日志: $(grep -a -c 'internet back (via' "$C")"
echo "printk6: $(grep -a -o 'echo 6 > /proc/sys/kernel/printk' "$C" | wc -l)  printk4窗口: $(grep -a -o 'echo 4 > /proc/sys/kernel/printk' "$C" | wc -l)"
echo "cursor_blink: $(grep -a -c cursor_blink "$C")"
echo "backoff: $(grep -a -c 'back off \${CD}s' "$C")"
