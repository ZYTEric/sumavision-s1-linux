# 硬件与启动链

## 设备

| 项 | 值 |
|---|---|
| 机型 | 数码视讯（SUMAVISION）S1 有线电视机顶盒 |
| 主板号 | `MB-AML8726M3 v1.06` |
| SoC | Amlogic AML8726-M3，单核 Cortex-A9 |
| 内存 | DDR3 1 GiB（内核可见 536 MiB） |
| NAND | Micron `MT29F32G` 4 GiB |
| SPI NOR | `M25L8006E`（存 U-Boot 与环境变量） |
| 内核 | `Linux 2.6.34.14`，`Machine: AMLOGIC MESON3 8726 M SKT SH` |
| 网口 | 1× 10/100M（eth0） |
| 无线 | 板载 8188EU（USB 总线，`rtl8188eu` 厂商驱动，2011 年版本） |
| 视频 | HDMI 1080p/720p，OSD 可用 |
| 按键 / RTC | **都没有**（无实体键、无电池时钟） |
| 调试口 | 4pin：`GND / RX / TX / 3.3V`，115200 8N1 |

## 启动链

```
上电 → SPI NOR 里的 U-Boot
     → upgrade_step=1 使 U-Boot 走 "Recovery Start..."
     → 从 SD 卡的第一个 FAT 分区读 uImage_recovery
     → 以 load/entry = 0x80008000 引导
     → 内核解压 → initramfs 作为根文件系统跑 /init
```

几个反复踩过的坑，写在这里省得下次再试：

- **文件名必须正好是 `uImage_recovery`**。U-Boot 里写死的，不是任意名字。
- NAND 的 `boot` 分区（mtd2）在早期被用户态 `nandwrite` 写坏过。**不要试图修**：
  任何从 Linux 里写 mtd2 的尝试都会让它更坏。现在的方案是彻底绕开它，
  只用 SD 卡引导。
- 热插拔 SD 卡不认（`mount: No such device`），换卡必须冷启动。
- 没有 RTC，开机时间永远是 1970-01-01，与云端通信时日志时间戳以
  `/proc/uptime` 为准，不依赖系统时钟。

## 电源与耐久

用户的使用方式是**每天晚上断电、白天上电**。因此整套设计的前提是：

- 根文件系统全在 RAM（initramfs），断电即恢复出厂，不存在"写坏文件系统"这件事
- 不写 NAND、不写 SD（SD 分区以只读方式挂到 `/mnt`）
- 所有配置编译进 initramfs，随镜像走
- 明确禁止"定时关机"这类软件开关机策略（用户此前在树莓派上因此烧过卡）

## 存储布局

| 设备 | 用途 | 是否写入 |
|---|---|---|
| SPI NOR | U-Boot + 环境变量 | 只在最初刷写时动 |
| NAND mtd2 | 原厂 boot 分区 | **已损坏，永不再写** |
| NAND mtd5 | 原厂 `/data`（yaffs2） | 已整片擦净，默认不挂 |
| SD 卡 FAT 分区 | 放 `uImage_recovery` | 只在刷机时由电脑写 |
| RAM | 根文件系统、`/tmp` 日志与状态 | 每次开机重建 |
