# 把 uImage 写成 SD 卡上的 \uImage_recovery，写完强制落盘再弹出。
#   用法: .\flash.ps1 -Image .\uImage.img -Drive F:
#
# 为什么这么啰嗦：FAT32 + 读卡器 + 直接拔，三者叠加时操作系统缓存没刷完就弹出，
# 会得到半截镜像，表现为 U-Boot 报 "Bad Magic Number" 或引导到一半卡死。
[cmdletBinding()]
param(
  [Parameter(Mandatory=$true)][string]$Image,
  [Parameter(Mandatory=$true)][string]$Drive
)

$ErrorActionPreference = 'Stop'
$dst = Join-Path ($Drive.TrimEnd('\') + '\') 'uImage_recovery'

if (-not (Test-Path $Image)) { throw "找不到镜像: $Image" }

# ---- 1. WriteThrough 写入 ----
# 注意：不要用 [IO.File]::Open 的 6 参重载，pwsh 7 下会报
# "Cannot find an overload ... argument count: 6"，改用 FileStream 构造。
$bytes = [IO.File]::ReadAllBytes($Image)
$fs = New-Object System.IO.FileStream($dst, [IO.FileMode]::Create, [IO.FileAccess]::Write,
        [IO.FileShare]::None, 8192, [IO.FileOptions]::WriteThrough)
try   { $fs.Write($bytes, 0, $bytes.Length); $fs.Flush($true) }
finally { $fs.Dispose() }

# ---- 2. 回读校验 ----
$src = (Get-FileHash $Image -Algorithm MD5).Hash
$out = (Get-FileHash $dst   -Algorithm MD5).Hash
if ($src -ne $out) { throw "校验失败: $src != $out" }
"MD5 OK: $src  ($($bytes.Length) bytes)"

# ---- 3. 锁卷 / 卸载 / 弹出 ----
$sig = @'
using System;
using System.Runtime.InteropServices;
public static class Vol {
  [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Auto)]
  public static extern IntPtr CreateFile(string n, uint acc, uint share, IntPtr sec,
      uint disp, uint flags, IntPtr tmpl);
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool DeviceIoControl(IntPtr h, uint code, IntPtr inb, uint inl,
      IntPtr outb, uint outl, ref uint ret, IntPtr ov);
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool CloseHandle(IntPtr h);
}
'@
if (-not ('Vol' -as [type])) { Add-Type -TypeDefinition $sig }

# 卷设备路径必须带冒号：\\.\F: 才是卷；\\.\F 会 GetLastError=2（找不到文件）。
# 这里兼容 -Drive 写成 "F" 或 "F:" 两种。
$dl   = $Drive.TrimEnd('\')
if ($dl -notmatch ':$') { $dl = $dl + ':' }
$h = [Vol]::CreateFile('\\.\' + $dl, [uint32]3221225472, 3, [IntPtr]::Zero, 3, 0, [IntPtr]::Zero)
if ($h -eq [IntPtr](-1)) { throw "打开卷失败: $Drive" }
$ret = 0
# FSCTL_LOCK_VOLUME / FSCTL_DISMOUNT_VOLUME / IOCTL_STORAGE_EJECT_MEDIA
[void][Vol]::DeviceIoControl($h, 0x00090018, [IntPtr]::Zero, 0, [IntPtr]::Zero, 0, [ref]$ret, [IntPtr]::Zero)
[void][Vol]::DeviceIoControl($h, 0x00090020, [IntPtr]::Zero, 0, [IntPtr]::Zero, 0, [ref]$ret, [IntPtr]::Zero)
[void][Vol]::DeviceIoControl($h, 0x002D4808, [IntPtr]::Zero, 0, [IntPtr]::Zero, 0, [ref]$ret, [IntPtr]::Zero)
[void][Vol]::CloseHandle($h)

"已弹出。取出卡 → 断电状态下插回盒子 → 上电。"
"约 40-60 秒后反向通道开始回池。"
