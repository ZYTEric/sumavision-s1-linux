# deploy-s1auth.ps1 — 盒子恢复后热替换 s1auth（v41）
# 前提：盒子已断电重上电，10.40.84.154:22 的 dropbear 握手正常
$cfg = 'C:\Users\ZYTEric\.ssh\s1box_config'
$b64 = 'D:\Project\S1\build\2026-12-06\s1auth-v41-arm.b64'
$wantMd5 = '92d82fa478fc3de56c5455ff276557de'

function Box([string]$cmd) { & ssh.exe -F $cfg s1box $cmd 2>&1 }

"== 1) 连通性 =="
Box "cat /proc/uptime; ls -l /bin/s1auth"

"== 2) 灌入新二进制 =="
$payload = (Get-Content -Raw -LiteralPath $b64).Trim()
$payload | & ssh.exe -F $cfg s1box "base64 -d > /tmp/s1auth.new && chmod 755 /tmp/s1auth.new && md5sum /tmp/s1auth.new"
Box "md5sum /tmp/s1auth.new"

"== 3) 校验并替换 =="
$got = (Box "md5sum /tmp/s1auth.new | cut -d' ' -f1").Trim()
if ($got -ne $wantMd5) { "!! md5 不符: $got != $wantMd5，已中止"; exit 1 }
Box "cp -f /bin/s1auth /tmp/s1auth.old 2>/dev/null; cp -f /tmp/s1auth.new /bin/s1auth; md5sum /bin/s1auth"

"== 4) 跑一次认证（看原始响应）=="
Box "/bin/s1auth -c /etc/campus.conf -D 2>&1 | tail -12"

"== 5) 复核在线状态 =="
Box "/bin/s1auth -c /etc/campus.conf 2>&1 | tail -3; cat /proc/uptime"
