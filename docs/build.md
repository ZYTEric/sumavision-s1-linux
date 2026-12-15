# 构建与刷写

## 组成

镜像 = 内核 `zImage` + 内嵌 initramfs（cpio），打成 U-Boot 的 `uImage`。

- 内核源码树：Amlogic 释放的内核源码（2.6.34.14），本项目放在 `/home/user/S1-clean`
- initramfs 内容由一份 spec 文件描述，`build-v8.sh` 里 `make zImage` 时打包进去
- 打包 `uImage` 用 `tools/mk-uimage.py`（64 字节头 + CRC，load/entry `0x80008000`）

## 交叉工具链

```
linaro 4.7.4 (arm-unknown-linux-gnueabi)     # 内核与用户态
sysroot: uclibc-root                          # 静态链接用
```

编译用户态二进制时注意：**这台板子上 glibc 静态二进制会直接
`FATAL: kernel too old`**，必须用 uClibc sysroot 静态链接。

## 典型流程

```bash
# 1. 内核 + initramfs
KSRC=/path/to/S1-clean
./tools/build.sh "$KSRC"

# 2. 出 uImage
python3 tools/mk-uimage.py "$KSRC/arch/arm/boot/zImage" uImage-vNN.img 0x80008000
```

`tools/build.sh` 会做三件事：`sh -n` 语法检查 init、确认 cmdline 里带
`consoleblank=0`、`make zImage`。

## 写卡

卡是 FAT32，只需要一个文件：`uImage_recovery`（覆盖写）。

PowerShell 侧务必做到"写完真落盘再弹出"，否则断电会得到半截镜像：

```powershell
$fs = [IO.File]::OpenWrite-with-WriteThrough   # 见 tools/flash.ps1
$fs.Flush($true)
# 然后 LOCK_VOLUME → DISMOUNT_VOLUME → IOCTL_STORAGE_EJECT_MEDIA
```

弹出后卷变成 `No Media`，要重新插拔才能再写 —— 这是正常的。

## 校验

镜像头上带 `hcrc` / `dcrc`，刷完对一眼 md5 与 hcrc 就能确认卡上内容正确：

```
uImage: uImage-v34.img
  size   = 6006512 bytes  (+64 hdr)
  load   = 0x80008000  entry = 0x80008000
  hcrc   = 0x470e0417   dcrc = 0x88e0edc6
```

## 调试手段（按可用性排序）

1. **反向通道**：盒子主动连云端的 9443，云端把 `127.0.0.1:19080` 转发到盒子的
   2325（裸 TCP shell）。这是唯一能在"盒子已经联网但 SSH 不通"时进去的路径。
2. **串口**：4pin 口 115200 8N1，能看完整 U-Boot 与内核日志，是刷砖后的救命通道。
3. **热点**：`S1-Linux` 无密码，`192.168.4.1`，DHCP 发 `192.168.4.100-200`。
   注意这里的 DHCP 是盒子的 udhcpd，不是上游。
