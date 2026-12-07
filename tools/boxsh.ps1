param(
  [Parameter(Mandatory=$true)][string]$Cmd,
  [string]$HostAddr = "192.168.4.1",
  [int]$Port = 2325,
  [int]$IdleMs = 2500,
  [int]$TotalMs = 30000
)
$ErrorActionPreference = "Stop"
$c = New-Object System.Net.Sockets.TcpClient
$c.NoDelay = $true
$c.Connect($HostAddr, $Port)
$s = $c.GetStream()
$s.WriteTimeout = 5000
$sw = [Diagnostics.Stopwatch]::StartNew()
$bytes = [Text.Encoding]::ASCII.GetBytes($Cmd + "`n")
$s.Write($bytes, 0, $bytes.Length)
$buf = New-Object byte[] 8192
$sb = New-Object Text.StringBuilder
$lastData = $sw.ElapsedMilliseconds
while ($sw.ElapsedMilliseconds -lt $TotalMs) {
  if ($s.DataAvailable) {
    $n = $s.Read($buf, 0, $buf.Length)
    if ($n -le 0) { break }
    [void]$sb.Append([Text.Encoding]::ASCII.GetString($buf, 0, $n))
    $lastData = $sw.ElapsedMilliseconds
  } else {
    if (($sw.ElapsedMilliseconds - $lastData) -gt $IdleMs) { break }
    Start-Sleep -Milliseconds 80
  }
}
$c.Close()
$sb.ToString()
