# 夜间放置测试采样：云端+盒子状态 + ESP 串口增量归档
# 由 Windows 计划任务每 15 分钟调用；纯脚本，不消耗对话。
$ErrorActionPreference = 'Continue'
if ((Get-Date).Hour -ge 7) { exit 0 }

$logDir = 'D:\Project\S1\_private\soak'
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd'
$log = Join-Path $logDir ('soak-' + $stamp + '.log')
$ser = Join-Path $logDir ('serial-' + $stamp + '.log')
$serState = Join-Path $logDir 'serial-state.txt'

# ---- 1) 云端 + 盒子 ----
$out = & ssh -i 'C:\Users\ZYTEric\.ssh\cloudsas_lumine_ed25519' `
    -o UserKnownHostsFile='C:\Users\ZYTEric\.ssh\cloudsas_known_hosts' `
    -o StrictHostKeyChecking=yes -o BatchMode=yes -o ConnectTimeout=12 `
    ZYTEric@49.232.244.212 'python3 /tmp/soak_probe.py' 2>&1
$txt = (($out | Out-String).Trim())
if (-not $txt) { $txt = 'PROBE_EMPTY (ssh 或探针失败)' }
Add-Content -Path $log -Value $txt -Encoding UTF8

# ---- 2) ESP 串口增量：先读 /status 拿 start/total，再按 /raw?from= 取新字节 ----
$from = [uint64]0
if (Test-Path $serState) {
    $s = (Get-Content $serState -Raw).Trim()
    if ($s -match '^\d+$') { $from = [uint64]$s }
}
$tmp = Join-Path $env:TEMP ('s1uart-' + $stamp + '.bin')
$note = ''
try {
    $st = Invoke-RestMethod -Uri 'http://192.168.44.1/status' -TimeoutSec 10
    $start = [uint64]$st.start
    $total = [uint64]$st.total
} catch {
    Add-Content -Path $log -Value ("SERIAL_FAIL status: " + $_.Exception.Message) -Encoding UTF8
    exit 0
}
if ($from -lt $start) {
    $note = (' [GAP:ring-wrapped start=' + $start + ' want=' + $from + ' lines=' + $st.lines + ']')
    $from = $start
}
if ($total -gt $from) {
    try {
        Invoke-WebRequest -Uri ('http://192.168.44.1/raw?from=' + $from) -OutFile $tmp -TimeoutSec 40 -UseBasicParsing | Out-Null
        $len = (Get-Item $tmp).Length
        if ($len -gt 0) {
            $bytes = [IO.File]::ReadAllBytes($tmp)
            $fs = New-Object System.IO.FileStream($ser, [IO.FileMode]::Append, [IO.FileAccess]::Write)
            try {
                if ($note) {
                    $mk = [Text.Encoding]::ASCII.GetBytes("`n===== ESP gap: asked from=$($from) start=$($start) =====`n")
                    $fs.Write($mk, 0, $mk.Length)
                }
                $fs.Write($bytes, 0, $bytes.Length)
                $fs.Flush()
            } finally { $fs.Dispose() }
        }
        Add-Content -Path $log -Value ("SERIAL from=$from total=$total new=$len" + $note) -Encoding UTF8
    } catch {
        Add-Content -Path $log -Value ("SERIAL_FAIL raw: " + $_.Exception.Message) -Encoding UTF8
    }
} else {
    Add-Content -Path $log -Value ("SERIAL idle total=$total" + $note) -Encoding UTF8
}
Set-Content -Path $serState -Value ([string]$total) -Encoding ASCII
Remove-Item $tmp -Force -ErrorAction SilentlyContinue

