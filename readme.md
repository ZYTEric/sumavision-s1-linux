# S1 Linux —— 数码视讯 S1（AML8726-M3）机顶盒的 Linux 固件

这是一个给数码视讯（SUMAVISION）S1 有线电视机顶盒用的非官方 Linux 固件。盒子从 SD 卡引导，内核与根文件系统全部运行在内存（initramfs）里，断电后回到初始状态。有线口接入校园网后，固件自动完成 SRun 门户认证并保持在线，Wi-Fi 提供开放热点，同时主动向一台公网 VPS 建立反向连接，使校外可以经 VPS 访问盒子与校内资源；运行日志也通过同一条出口回传到 VPS。

这份固件目前部署在作者的校园网环境中 7×24 运行，状态核对到 2026-12-20。

- 硬件：[`docs/hardware.md`](docs/hardware.md)
- 构建与刷写：[`docs/build.md`](docs/build.md)
- 校园网自动认证：[`docs/campus-auth.md`](docs/campus-auth.md)
- 反向通道协议：[`docs/protocol.md`](docs/protocol.md)
- 日志通道：[`docs/log-channel.md`](docs/log-channel.md)
- 踩过的坑：[`docs/pitfalls.md`](docs/pitfalls.md)

---

## 这是什么

项目始于 2026 年 12 月对一台闲置 S1 机顶盒的改造。原机 NAND 的 `boot` 分区在早期实验中被用户态的 `nandwrite` 写坏，此后方案改为只从 SD 卡引导：SPI NOR 中的原厂 U-Boot 在 `upgrade_step=1` 时进入 Recovery 模式，读取 SD 卡 FAT 分区的 `uImage_recovery`，加载由 zImage 和内嵌 initramfs 组成的镜像，运行其中的 `/init`。

整套系统由三部分组成：

- 盒子端：`src/rootfs/`（init 与配置模板、小工具）和 `src/agent/`（五个静态链接的 C 程序：s1auth、s1agent、s1logd、s1shell、s1dhcpd）。
- 构建与工具：`tools/` 下的内核与 initramfs 构建脚本、uImage 打包、写卡、校验和测试工具。
- 云端参考实现：`src/server/` 下的 `s1relay.py`（9443 首包分流、连接池、日志通道、端口转发）、`s1socks.py`（127.0.0.1:1080 白名单 SOCKS5）、`s1logq`（日志查询工具）和 `s1relay.logrotate`（relay 日志轮转模板）。

固件产物是一个单文件 uImage。账号、门户地址、网关 MAC、`MAGIC`/`TOKEN` 这类配置在构建时放入 initramfs 的 `/etc/`，不进入仓库；模板为 `src/rootfs/etc/*.example`。

## 硬件条件

| 项 | 值 |
|---|---|
| 机型 | 数码视讯（SUMAVISION）S1 有线电视机顶盒 |
| 主板号 | `MB-AML8726M3 v1.06` |
| SoC | Amlogic AML8726-M3，单核 Cortex-A9 |
| 内存 | DDR3 1 GiB，内核可见 536 MiB |
| NAND | Micron `MT29F32G`，4 GiB（boot 分区 mtd2 已损坏，不再写入） |
| SPI NOR | `M25L8006E`，存 U-Boot 与环境变量 |
| 内核 | `Linux 2.6.34.14`，`Machine: AMLOGIC MESON3 8726 M SKT SH` |
| 网口 | 1× 10/100M（eth0） |
| 无线 | 板载 8188EU（USB 总线，2011 年的厂商驱动 rtl8188eu） |
| 视频 | HDMI 1080p/720p，OSD 可用 |
| 按键 / RTC | 都没有 |
| 调试口 | 4pin：`GND / RX / TX / 3.3V`，115200 8N1 |

启动链：

```
上电 → SPI NOR 里的 U-Boot
     → upgrade_step=1 使 U-Boot 走 "Recovery Start..."
     → 从 SD 卡的第一个 FAT 分区读 uImage_recovery
     → 以 load/entry = 0x80008000 引导
     → 内核解压 → initramfs 作为根文件系统跑 /init
```

这组硬件决定了固件里几条固定的边界：

- 启动只靠 SD 卡 recovery；正常运行时不再写 SPI NOR 和 NAND。SD 卡以只读方式挂到 `/mnt`，只在刷机时由电脑写入。
- 没有 RTC，开机后系统时间是 1970-01-01，固件内所有时间与超时判断都基于 `/proc/uptime`。
- 没有实体按键，开关机只能靠外部断电。
- 板载 8188EU 可以工作在 AP 模式，但驱动不上报 STA 关联状态，无法作为客户端连接上游 Wi-Fi 热点，上网只走有线口。
- 内核为 2.6.34.14，只能运行静态链接的 uClibc 程序；glibc 静态二进制启动时报 `FATAL: kernel too old`。
- 可用内存 536 MiB，适合轻量常驻服务。

SD 卡热插拔不识别，换卡后需要冷启动。

## 软件条件

- 内核：Linux 2.6.34.14，由 Amlogic GPL 释放的源码树自行编译，工具链与步骤见 `docs/build.md`。
- 用户态：静态链接的 uClibc（busybox 提供基础命令），不使用 glibc，也不使用 libc 的时间与睡眠函数（这块板子的静态 uClibc 实现有缺陷，见 `docs/pitfalls.md`）。
- 根文件系统：initramfs 全部在内存，`/tmp` 是 tmpfs；`/init` 约 800 行 sh，负责挂载、模块加载、DHCP、认证守护、热点、隧道客户端和日志守护。
- 盒子端程序（`src/agent/`）：`s1auth.c`（SRun 门户认证，纯 socket + 自实现哈希）、`s1agent.c`（反向通道客户端，16 条待命连接）、`s1logd.c`（日志上行）、`s1shell.c`（裸 TCP shell）、`s1dhcpd.c`（热点 DHCP 服务端）。
- 盒子端配置（不入库）：`/etc/campus.conf`（`CAMPUS_USER`、`CAMPUS_PASS`、`CAMPUS_PORTAL`、`CAMPUS_AC`）、`/etc/s1agent.conf`（`MAGIC`/`TOKEN`）、`/etc/uplink-mac`、`/etc/wifi-mac`；也可以把 `campus.conf` 放在 SD 卡根目录 `/mnt/campus.conf`，优先级更高。
- 云端：一台有公网地址的 Linux 服务器，装有 python3（`s1relay.py` 只用标准库），开放 9443/TCP，凭据通过环境变量 `S1_MAGIC`、`S1_TOKEN` 提供。参考文件在 `src/server/`。
- 构建机：Linux 或 WSL，含 ARM 交叉编译工具链与内核源码树（`tools/build.sh "$KSRC"`）。

## 适用场景

这个项目面向的场景是：一台没有公网地址、位于校园网内部的 S1 盒子，通过有线口接入校园网，自动完成 SRun 门户认证，并在认证掉线后自己恢复；盒子主动向一台公网 VPS 建立反向连接，使校外的使用者可以访问盒子本身（管理 shell、SSH）与校内资源（经 VPS 转发到校内的业务站点或内网地址）。盒子同时可以开一个本地开放热点，提供应急维护入口。

在这个主场景之外，仓库里的各部分与场景的绑定程度不同：

| 部分 | 与场景的关系 |
|---|---|
| SD 卡引导、uImage 打包、全内存根文件系统 | 同款 S1 硬件通用，是整套东西的底座 |
| 内核 + 静态 uClibc 用户态（`src/agent` 五个程序） | 通用底座，可按需要裁剪或增加静态程序 |
| 有线 DHCP、开放热点 `S1-Linux`（`192.168.4.1`）、HDMI 控制台、断电安全开关机 | 通用 |
| 校园网自动认证（`s1auth`、`auth-wd`、`portal_*`） | 只适配 SRun 门户，门户地址、`ac_id`、无感知规则与门户版本相关 |
| 借用已认证设备的 MAC（`/etc/uplink-mac`） | 与具体学校的网络管理方式相关 |
| 反向隧道 `s1agent` ↔ `s1relay.py`（9443 首包分流） | 协议与转发框架通用；转发目标与白名单是占位，需要替换 |
| SOCKS 白名单、SCOW 与内网业务反代（19082、1080） | 为作者的校园业务写的，域名和网段均为占位 |
| 日志通道 `s1logd` / `s1relay` / `s1logq` | 通用，按 bootid 落盘、轮转和查询工具可直接复用 |
| 本机代理套装（FlClash 规则、11080/11081 等） | 作者本机的环境配置，不在本仓库，也不随固件交付 |

### 校园网认证的适用范围

认证客户端适配的是**深澜（SRun）门户**的 PC 网页认证接口：`/cgi-bin/get_challenge` 取质询、`/cgi-bin/srun_portal` 登录、`/cgi-bin/rad_user_info` 查会话，以及 `/srun_portal_pc` 的无感知（MAC）敲门。算法细节见 `docs/campus-auth.md`，包括 HMAC-MD5、XXTEA 加乱序字母表 base64、`chksum` 的拼接方式，以及 `ecode==0` 仍需检查 `error` 字段等经验。

实际验证过的只有作者所在学校的门户版本 `SRunCGIAuthIntfSvr V1.18 B20220725`。其他学校的 SRun 门户在版本、参数、无感知规则上可能不同，需要自行抓包核对；锐捷 ePortal、Dr.COM 等其它类型的门户不适用，需要另写认证客户端。

认证所需的四个配置项（`CAMPUS_USER`、`CAMPUS_PASS`、`CAMPUS_PORTAL`、`CAMPUS_AC`）写在 `/etc/campus.conf` 或 `/mnt/campus.conf`，模板见 `src/rootfs/etc/campus.conf.example`。门户地址不配置时回退为占位值 `10.0.0.1`。

### 其他用途的可行性

固件的底座（SD 引导、全内存 rootfs、热点、日志通道、反向隧道框架）不依赖校园网认证，可以用来承载别的小型常驻程序，前提是程序能以静态 uClibc 方式编译并在 536 MiB 内存、2.6.34 内核下运行。镜像的裁剪和打包由 `tools/build.sh` 与 `src/rootfs/init` 决定，当前版本是针对上述校园网场景定制的构建配置，换用途需要修改构建与 init。

仓库中与场景相关的地址和标识全部是占位值（`10.0.0.x`、`203.0.113.x`、`example.edu.cn`、`2025000000001`、`YourWiFiSSID` 等），使用者需要替换成自己的。

## 解决的问题

- **让旧机顶盒在没有磁盘写入风险的前提下长期运行**：根文件系统在内存，系统盘只读挂载，断电不损坏文件系统；NAND 损坏后完全绕开 NAND，从 SD 卡引导。
- **校园网 SRun 门户自动认证与自愈**：开机自动取质询、登录、查会话；掉线后按退避策略重登，门户本身不可达时跳过重登以避免无效请求；无感知优先、账密兜底。
- **校内无公网 IP 的访问问题**：盒子主动外连 VPS，云端只开 9443 一个端口并按首字节分流，得到运维 shell（19080）、SSH（19081）、业务反代（19082）和白名单 SOCKS（1080）入口。
- **断电后故障现场丢失的问题**：s1logd 把盒子 `/tmp/s1.log` 的正文、心跳与每 5 分钟统计经同一条 9443 连接回传到 VPS，按 bootid 落盘并轮转；另有 ESP32 串口黑匣子用于抓开机日志和内核崩溃。
- **这块板子与老内核的一系列具体缺陷**：控制台死锁（printk 进 fbcon 取锁）、静态 uClibc 时间函数失效、`net_ok` 误判通网、日志文件换 inode 后回传冻结、`nc -w` 不生效导致守护卡死等，处理和验证过程记录在 `docs/pitfalls.md` 与文末附录。

## 当前状态

截至 2026-12-20，盒子在校园网正式位置 7×24 运行。SD 卡上是 `uImage-v45.img`（6,047,792 B，md5 `8fb52b3127d8d106d0529c4e290b406b`，bootid `c5093c11`）；`uImage-v46.img`（6,048,556 B，md5 `e75ea407809df28a2d6d5ba4b0365329`）已构建，其中 `s1logd` 已在线热换到盒子上，整镜像还没有写入 SD 卡。

| 指标 | 实测 | 说明 |
|---|---|---|
| 上电到联网 | 24 秒 | 正式位置实测：DHCP → `UPLINK OK` → 16/16 入池 |
| 认证 | 全自动 | 无感知优先，miss 走账密，凭据在 `/etc/campus.conf`（不入库） |
| 掉线自愈 | 自动重登 | `net_ok` 为 HTTP 内容校验（v45），掉线后自动重登并退避 |
| 日志 | 持续回传 | `s1logd` 已修 `/tmp/s1.log` 换 inode 后冻结的问题（v46，在线热换） |
| 时间基座 | `/proc/uptime` + ARM `svc` | 静态 uClibc 时间函数全失效，见 `docs/pitfalls.md` |

认证算法在真机上验证通过；从 v41 到 v46 的迭代同时解决了认证成功后约 8 秒整机静默的内核控制台死锁、探测超时、`net_ok` 假阳性和日志回传冻结等问题。

## 功能一览

| 能力 | 状态 |
|---|---|
| 从 SD 卡引导（不碰 NAND） | ✅ |
| 根文件系统全在 RAM，断电即复位 | ✅ |
| 有线 DHCP 上网（可借用已认证设备的 MAC，常驻续租） | ✅ |
| 校园网 SRun 门户自动认证（账密 + 无感知） | ✅ |
| 认证守护：掉线自动重登、退避、门户门禁 | ✅ |
| 开放热点 `S1-Linux`，`192.168.4.1`，DHCP 池 `.100–.200` | ✅ |
| 反向通道：盒子主动连 VPS 9443，云端提供 `19080/19081/19082` 三个入口 | ✅ |
| 日志上云：正文 + 心跳 + 每 5 分钟计数 | ✅ |
| HDMI 控制台（`console=tty0`，不静屏） | ✅ |
| 断电安全（`s1-poweroff` 先 sync 再 `poweroff -f`） | ✅ |
| WiFi 客户端模式（连上游热点） | ❌ 驱动不支持 |
| 板上按键 / RTC | ❌ 硬件没有 |
| 本地加密或鉴权 | ❌ 有意不做，全部放在云端 |

## 系统结构与设计约束

```
上电 → SPI NOR U-Boot → SD 卡 FAT 分区里的 uImage_recovery → 0x80008000
     → zImage + 内嵌 initramfs
     → /init
        ├─ 挂 proc/sys/dev，起 syslog 环形缓冲（/tmp/s1.log）
        ├─ insmod 8188eu.ko rtw_initmac=<wifi-mac>
        ├─ udhcpc 走 eth0（MAC 来自 /etc/uplink-mac；拿到租约后不退出了，后台自动续租）
        ├─ s1auth 认证校园网门户（凭据来自 /etc/campus.conf，无感知优先）
        ├─ 起 auth-wd 守护：探网 → 门禁 → 无感知/账密 → 退避
        ├─ hostapd + udhcpd -f 起热点
        ├─ s1shell 127.0.0.1 2325     ← 云端 19080 的落点
        ├─ /bin/tunnel.sh（旧方案，现已由 s1agent 取代）
        ├─ s1agent  → 向云端 9443 建 WORKERS 条待命连接
        └─ s1logd   → 向云端 9443 建 1 条日志连接
```

设计上有三条贯穿代码的约束：

1. 不写盘。根文件系统是 initramfs，`/tmp` 在内存里，SD 只读挂载。这样不会写坏文件系统，代价是故障现场随断电消失，因此有了日志通道。
2. 不在盒子上做安全。盒子没有加密、没有账号，热点开放；认证、访问控制与审计都放在云端的 VPS 上。
3. 不使用 libc 的时间函数。这块板子的静态 uClibc 时间与睡眠实现失效，时间逻辑全部改用 `/proc/uptime` 加 ARM 内联 `svc 0`。

## 构建与部署

构建在 Linux 或 WSL 下进行，步骤与依赖见 `docs/build.md`；下面的命令概括了流程：

```bash
# 1. 准备（一次）
git clone <this-repo> s1 && cd s1
#    内核源码树放在任意位置，下面用 $KSRC 指代

# 2. 编译
./tools/build.sh "$KSRC"
python3 tools/mk-uimage.py "$KSRC/arch/arm/boot/zImage" uImage.img 0x80008000

# 3. 写卡（FAT32，文件名必须是 uImage_recovery）
#    Windows 下使用 tools/flash.ps1（WriteThrough + Flush(true) 后弹出）

# 4. 配置
cp src/rootfs/etc/s1agent.conf.example  <rootfs>/etc/s1agent.conf   # 填自己的 MAGIC/TOKEN
cp src/rootfs/etc/uplink-mac.example    <rootfs>/etc/uplink-mac     # 填要借用的 MAC
cp src/rootfs/etc/wifi-mac.example      <rootfs>/etc/wifi-mac
cp src/rootfs/etc/campus.conf.example   <rootfs>/etc/campus.conf    # 填校园网账号/门户地址

# 5. 断电状态下插卡、上电。约 40–60 秒后开始回池
```

云端侧需要一个能接受 `HELLO/T/L` 协议的对端。`src/server/s1relay.py` 是本项目自用的参考实现（纯 Python，无第三方依赖），凭据全部走环境变量，不含硬编码密钥。同目录 `s1socks.py` 是 127.0.0.1:1080 的 SOCKS5 落地，域名与网段白名单为占位示例；`s1logq` 用于在服务器上查看盒子回传的日志；`s1relay.logrotate` 是 `/var/log/s1relay.log` 的轮转配置模板。

## 仓库结构

```
.
├── readme.md
├── LICENSE
├── docs/
│   ├── hardware.md        硬件、启动链、存储布局
│   ├── build.md           工具链、编译、写卡、校验
│   ├── campus-auth.md     SRun 门户认证算法、无感知、守护策略、排错
│   ├── protocol.md        HELLO/T/P 反向通道协议与 9443 端口分流
│   ├── log-channel.md     S1LOG 日志通道、预算、服务端落盘
│   └── pitfalls.md        已知坑与死路（含时间基座事故、控制台死锁）
├── src/
│   ├── rootfs/
│   │   ├── init           initramfs 的 init（开机编排 + 认证守护，800 行 sh）
│   │   ├── etc/           hostapd / udhcpd / passwd / *.example
│   │   └── bin/           s1-poweroff, s1-reboot
│   ├── agent/
│   │   ├── s1auth.c       SRun 门户认证客户端（纯 socket + 自实现哈希）
│   │   ├── s1dhcpd.c      精简 DHCP 服务端（给热点用）
│   │   ├── s1agent.c      反向通道客户端（待命池 + 隧道）
│   │   ├── s1logd.c       日志上行（正文 + 心跳 + 自观测）
│   │   └── s1shell.c      绑地址的裸 TCP shell（busybox nc 没有 -s）
│   └── server/
│       ├── s1relay.py     服务端参考实现（汇总分流 / 日志通道 / 转发）
│       ├── s1socks.py     127.0.0.1:1080 SOCKS5 落地（域名/网段白名单）
│       ├── s1logq         服务端盒子日志查询小工具（list/tail/grep/hb/dead）
│       └── s1relay.logrotate  /etc/logrotate.d/s1relay 的配置模板
├── tools/
│   ├── build.sh           内核 + initramfs 构建
│   ├── mk-uimage.py       uImage 打包（含 hcrc/dcrc）
│   ├── flash.ps1          写卡 + 校验 + 强制弹出
│   ├── chk-initramfs.sh   校验 cpio 里的 /init 与关键二进制
│   ├── boxsh.ps1          从本机经云端进盒子 shell
│   ├── srun-*.js          门户算法在 Node 侧的复现与对照实验
│   ├── esp32/             ESP32 串口黑匣子固件（抓盒子的启动日志）
│   ├── soak/              长跑采样（probe.py + soak-run.ps1）
│   └── net/               本机路由/门户可达性排查脚本
└── archive/
    └── trial-and-error.md  试错台账：两晚里所有走不通的路
```

工作目录不入库，`.gitignore` 中逐条列出。本地按用途分层：

```
build/          今日在编的构建工作区（build/2026-12-06 是 v41 那一版，含 rootfs-v5 与镜像）
backups/        镜像/只读分区/原卡文件的备份，回滚用
vendor/         厂商件：晶晨线刷工具、原厂公版固件、第三方 ipk（只读）
legacy/         旧构建、早前实验目录、一次性排障脚本
sources/        内核源码树（Amlogic GPL 释放，数百 MB）
_private/       凭据、私有复盘记录、串口日志（永不外发）
```

## 安全模型与凭据

这份固件不包含任何加密和本地鉴权，这是设计选择：

- 热点开放，能收到信号的人都能连上，也能访问 `192.168.4.1`。
- 盒子上没有密码、没有密钥交换、没有 TLS。
- 对外暴露全部通过云端 VPS：VPS 只监听 9443，按首字节分流，凭 `MAGIC` + `TOKEN` 识别盒子；运维入口只绑 `127.0.0.1`。

因此 `MAGIC`/`TOKEN` 相当于反向通道的口令，需要由使用者自行生成，公开示例里的值只有占位作用。

仓库不包含任何真实凭据、私钥、主机密钥、真实 MAC 与云端地址，相关位置全部是 `.example` 占位；正文中出现的 `10.0.0.x`、`203.0.113.x` 等地址同样是示例占位，真实门户地址写在不入库的 `campus.conf` 的 `CAMPUS_PORTAL` 中。

`uplink-mac` 机制借用一台已通过 Portal 认证的设备的 MAC 来复用其会话。这在技术上成立，是否合规取决于所在网络的管理规定，由使用者自行判断，本项目不对此背书。

## 已知限制

- 单核 Cortex-A9、536 MiB 可用内存，适合轻负载。
- 内核 2.6.34，只能运行静态 uClibc 用户态，glibc 程序无法运行。
- 8188eu 为 2011 年的厂商驱动，进入坏状态后只能断电恢复。
- 没有 RTC，系统时间从 1970 开始；依赖时间的逻辑使用 `/proc/uptime`。
- 无状态：每次开机 `bootid` 都变化，云端日志按 bootid 分文件。
- 无线网卡不能作为客户端连接上游热点。
- 没有本地鉴权（见上一节）。

## 许可

MIT，见 `LICENSE`。

内核源码来自 Amlogic 的 GPL 释放，其许可证以原发布为准；`src/` 下本项目的用户态代码与脚本为 MIT。

---

# 附录：工作记录

从"这是台什么机器"到"v34 稳定运行"，两天。下面按时间线摘录整理。
所有失败尝试的完整过程记在 [`archive/trial-and-error.md`](archive/trial-and-error.md)，比这里详细，里面全是"看起来该成功但就是不成"的路。

## 2026-12-05 · 摸底

- 确认机型与主板：`MB-AML8726M3 v1.06`，AML8726-M3，NAND `MT29F32G`，
  SPI NOR `M25L8006E`，8188EU 无线
- 4pin 调试口接上，115200 拿到 U-Boot 与内核日志
- 确认 `upgrade_step=1` 会让 U-Boot 走 `Recovery Start...`，从 SD 卡读
  `uImage_recovery`，load/entry `0x80008000`

## 2026-12-06 · 刷机与事故

- 首次成功从 SD 引导 Linux，根文件系统在 RAM
- **事故**：用户态 `nandwrite` 写 mtd2，boot 分区损坏。此后彻底改为只从 SD 引导，
  不再尝试修复 NAND
- 确认 glibc 静态二进制 `FATAL: kernel too old`，改用 uClibc sysroot
- 打通有线 DHCP、热点、HDMI 控制台；确认 WiFi 客户端模式不可用（驱动不上报关联）
- 反向通道第一版：dropbear 反向隧道，失败（KEX 收尾 RST）
- 改成自研 `HELLO/T/P` 协议，`s1agent` + `s1relay.py` 打通

## 2026-12-07 · 日志通道与时间基座

这一天几乎全花在同一个 bug 上。

**症状**：`.hb` 在无人操作时持续增长，15 秒 +13 KB；杀掉 `s1logd` 后仍在增长。
一开始判定是服务端重复落盘。

**证伪**：服务端给出硬反证（3 秒内 9,802 次 `recv` 每次 1 字节逐字节读、同期
`write` 297 次每行 51 字节、`sendto` 0 次、200 条同帧只落 1 行）。用 `SIGSTOP`
冻住 `s1logd` 后云端 `bytes_received` 5 秒增量为 0，`SIGCONT` 立刻恢复
+17 KB/5s。源头在盒子侧。`/proc/<pid>/io` 的 `wchar=89 B` 是量错了 pid ——
busybox init 起子进程 + 看护重启，抓到的是包装 shell。

**定位**：`now_ms()` 用 `clock_gettime`，在这块板子的静态 uClibc 上返回成功
但不写结构体，读到 `-5.1e18` 这种野值，心跳"距上次≥120s"的判断恒真。

**逐版修复**（每一版都要拔卡、写卡、装盒、上电，这是全程最大瓶颈）：

| 版本 | 改动 | 真机结果 |
|---|---|---|
| v28 | 原版 | `now_ms` 取野值 → H 帧 65–97 帧/秒 |
| v30 | 心跳挂 `/proc/uptime` 整秒 + 每分钟硬上限 7 条 | H 帧归零；但自观测行仍用 `gettimeofday` → 15 秒 100 KB |
| v31 | `now_ms` 改 `/proc/uptime`，睡眠改 `select` | `selftest sleep200=0`（select 也不睡），`loops` 189570/65s |
| v32 | `socketpair` + `SO_RCVTIMEO` | `recv` 永不返回，卡死在启动自检，日志不上线 |
| v33 | ARM 内联 `svc 0`（`__NR_nanosleep=162`） | 生效，但每次只睡 1 tick（10ms），`loops` ≈ 96/秒 |
| **v34** | `/proc/uptime` 作截止钟，每次最多补 50ms，睡够为止 | **全绿**：`sleep200=1000`、`loops` +500/分钟、心跳 120 秒一条 |

**关键旁证**：同一块板上动态链接的 busybox `sleep 2` 真的睡 2 秒，且
`/proc/uptime` 与之 1:1 同步 —— 内核没问题，坏的是我们链接的那层 libc。

**版本台账**：

| 版本 | 大小 | md5 |
|---|---|---|
| v22 | — | `0B25762F677DEE9F29065C4DBC348B60` |
| v27 | 5,948,184 | `e6a7cf1e7ae61329801da023797d7ae3` |
| v29 | 6,006,092 | `5cc82e69501a6f30574578efef606c80` |
| v30 | 6,006,092 | `494840d0fc304306b4b44965294ee27f` |
| v31 | 6,000,664 | `4392f5502b7ce7c5f9c802be6c103d4d` |
| v32 | 6,000,720 | `f9039e4e6f9a10a3c54f306ec574edd9` |
| v33 | 6,000,644 | `048322c5d94468d11be477997beaad08` |
| **v34** | **6,006,512** | **`5174aed771a8a115b7feecf3055de20c`** |

**同日完成的其他事**：

- 云端加固：正文 16 KB/s 限速 + 128 KB 突发、心跳防抖（同帧 10s / 字段变化 3s）、
  每 300 秒一行 `stats frames= hb= hb_skipped= dropped= seq=`
- 更正了两份早期工作记录（`11`、`12`）里"责任在服务端"的错误结论，
  把根因、证据与三点结论写了进去
- 排除一个误报：`udhcpd gone` 只出现在旧 bootid 的日志里，当前 boot 的行为 0，
  内存中只有 1 个 `-f` 实例

## 2026-12-08 · 校园网认证与内核死锁

前一天的通路是"借一台已认证设备的 MAC 复用会话"。这一天把认证搬到了板上：
盒子自己拿账密换会话，自己守着不掉。

**认证算法**（细节见 `docs/campus-auth.md`）。本校门户是
`SRunCGIAuthIntfSvr V1.18 B20220725`，取质询 → 登录 → 查会话三个 CGI。
对齐门户 JS 的过程中有三个反直觉点：`password` 参数带 `{MD5}` 前缀但值必须是
`HMAC-MD5(token, pass)`；`info` 里放的是**明文密码**再 XXTEA 加密；base64 用的是
门户自带的乱序字母表。还有一条：**`ecode==0` 不等于成功**，账号错时 ecode
也是 0，必须同时看 `error`。

认证通过后出现的问题是整机静默：约 8 秒后串口全静默、热点消失、ping 断。串口抓到的是：

```
addrconf_rs_timer (软中断) → printk → vt_console_print → fbcon 光标
  → bit_cursor → osd_cursor → osddev_cursor → mutex_lock
  → scheduling while atomic → __schedule_bug 再 printk → console_sem 占死
```

软中断里打了一条 printk，一路走到 OSD 驱动里去拿互斥锁。逐版拆：

| 版本 | 改动 | 真机结果 |
|---|---|---|
| v41-3 | 关 IPv6 + `printk=4` | 卡死消失，**但 init 自己的日志也全没了** |
| v41-4 | `printk=6` + `cursor_blink=0` + 退避 | 日志回来，立刻冒出 `ifconfig` 的 BUG |
| v41-5 | 给三处 `ifconfig` 套 loglevel 窗口 | BUG 消失，只剩 init 前的两条 `swapper` 警告 |
| **v41-6** | 加 `portal_ok()` 门户门禁 + 恢复留痕 | 断网 1 分钟：零无效重登，插回 45 s 自动恢复 |

v41-4 暴露出的原因是：`ifconfig eth0 up` 时内核网卡驱动在
原子上下文里打了一条 `KERN_WARNING`（`ether leave all muticast module`），
调用链是 `devinet_ioctl → __dev_open → set_multicast_list → printk`。
`loglevel=4` 把这条警告屏蔽了，所以"改 4 就干净、改 6 就冒 BUG"。解决办法是把 `ifconfig`
包进一个 loglevel 窗口：进窗口降到 4，出窗口立刻回 6。

**认证守护的两次断网实测**也纠正了一个认知：短暂掉线 **SRun 会话不会注销**
（拔线 1 分钟，`add_time` 一分未变）。"没网"不等于"认证掉了"，
重登只会白撞 BAS、还可能触发限流。v41-6 的门禁就是为此加的：
门户本身不可达时直接跳过，只留一行
`auth-wd: portal unreachable -> skip re-auth`。

**版本台账（v41 系列）**：

| 版本 | 大小 | md5 | 备注 |
|---|---|---|---|
| v41-1 | 6,045,316 | `1652e60fa116135c8bbe903e919c9170` | 首次认证成功，8 s 后 fbcon 卡死 |
| v41-2 | 6,045,252 | `f3607ca2ecbaa094b88bef86cecd0212` | 加认证常驻，未单独上机 |
| v41-3 | 6,045,276 | `8e5d45e6d997b8fdd649956e28187a93` | 关 IPv6 + printk4 |
| v41-4 | 6,046,556 | `2f3ee74bf390cce687bbe28553cf1264` | printk6 + cursor_blink0 + 退避 |
| v41-5 | 6,046,240 | `73e790a9b4dd92373fc7bc1f454bf283` | + 三处 loglevel 窗口 |
| **v41-6** | **6,046,520** | **`7F786E41B11651D99DDE741031F66D2D`** | + 门户门禁、恢复日志 |

## 调试过程中的四点结论

1. **单侧计数不能作为归因依据**。`wchar`、日志行数、`bytes_received` 都可能
   因为看护结构、轮转、重复解析而失真。`SIGSTOP` 做归零实验才是硬证据。
2. **每层修复都配有自证指标**。`selftest`、`loops`、`stats` 这三样如果一开始就有，
   这个 bug 大概只需要两个镜像而不是六个。
3. **平台级异常先证伪平台本身**。花在 dropbear、select、socketpair 上的
   时间，本质都是先假设 libc 正常。一个 20 行的 `sleep` 对照实验能省一整天。
4. **调低日志级别会把 bug 一起藏掉**。`loglevel=4` 让 `ifconfig` 的原子上下文
   BUG"消失"了六个小时，实际是那条警告被屏蔽；恢复日志级别后问题立刻重现。

## 2026-12-18 · 认证被踢 + 探测卡死（v44）

连续三天白天"静默失联"（06:00 上电、10:57 / 15:13 / 11:23 云端同时掉 16 条连接、当天不再回来）。
云端只能看到连接消失，盒子侧靠 ESP32 串口抓现场才看清真相：**盒子一直活着，没死**。

**根因链**：

1. 校园网 SRun 会话被踢（门户 `10.0.0.1:80` 可达，其余全断，时间不固定）；
2. `auth-wd` 在 10:57 第一次走到 `net_ok()` 的兜底 `nc -w 3 223.5.5.5 443` 时，
   busybox nc 的 `-w` 在这块板子的 uClibc 上没生效 —— 进程停在 `poll_schedule_timeout`
   挂了 3.5 小时（`ps` 里 PID 14341 一直挂着），整条认证守护循环从此卡死；
3. 于是没人重登门户，wdog 开始 16 个 agent 每 90 秒重启一轮、每 3 轮重拨 DHCP；
4. `dhcp_start()` 判"拿到 IP"只看 `ifconfig` 非空，而 `killall udhcpc` 并不会清掉旧地址，
   导致日志里连续 6 条 `eth0 got ip after redial` 全是假阳性；
5. 12:47 租约到期后 `udhcpc -n` 退出，被反复拉起、每次 ~12s 拿不到租约就退。

**现场恢复**：经 ESP32 `/tx` 串口 shell 手工跑 `/tmp/bin/s1auth -c /etc/campus.conf -i <ip>`
→ `RC=0`，ping 立刻恢复，1 分钟内 16/16 重新入池（14:18:54 云端 `pool=16`）。

**v44 修复**（`src/rootfs/init`）：

- 新增 `nc_bounded <秒> <stdin|none> <stdout|none> [nc 参数...]`：后台起 nc，每秒看
  `/proc/<pid>/stat` 状态（Z 即结束），超时 `kill` → 兜底 `kill -9`，返回 124。
  `net_ok` / `portal_ok` / `portal_macauth` / 上行云的 `nc` 探测全部改走它；
- `dhcp_start()` 先 `ifconfig eth0 0.0.0.0` 清掉旧地址再起 udhcpc，等真租约；
- boot banner 改为 `v44 bounded-probe+dhcp-flush, cloud 9443`。

**版本台账**：

| 版本 | 大小 | md5 | 备注 |
|---|---|---|---|
| v43 | 6,047,488 | `A1D7354F38D70B5784E01C365A4B479E` | 让出 443 改连 9443 + DHCP 续租 |
| **v44** | **6,047,592** | **`515ac96400e233ff1be03367713f0108`** | 探测硬超时 + dhcp 重拨清旧址 |

**同日晚补充**：
- v44 已写入 SD 卡 `F:\uImage_recovery`（md5 回读 `515AC96400E233FF1BE03367713F0108`），v43 留在 `F:\bak\uImage_recovery.v43`。
- ESP32 固件新增云端回传（`tools/esp32/s1_serial_sniffer`，凭据放 gitignore 的 `src/secrets.h`）：
  STA 自动连测试 WiFi，经 VPS mosquitto 1883 推串口日志到 `s1/esp32/log`
  （VPS 上 `s1esp-log.service` 落盘 `/var/log/s1/esp32.log`），
  订阅 `s1/esp32/cmd` 把 `sudo s1esp '<命令>'` 发来的文本写进盒子串口。
  实测：STA 拿到 192.168.1.100、MQTT online、`cmds:1`、日志落盘成功。

## 2026-12-18 晚 · v44 复现：net_ok 假阳性（v45）

用户手动把盒子挤下线后，v44 没有自愈：s1relay 掉到 `alive=0 pool=0/24`，
3 分钟里串口与 `/tmp/s1.log` 一条 `auth-wd` 日志都没有（`sleep 15` 进程还在，说明循环没卡死）。

**现场实测定因**（经 ESP32 串口在盒子上直接跑 `/init` 里的函数）：

- 把 v44 的 `net_ok` 原样抽出来跑：公网已断（ping 223.5.5.5 / 1.1.1.1 均 100% 丢包），
  但 `net_ok` 仍返回 **0（通网）**，耗时 4 秒；
- 逐条拆开：`nc -w 3 223.5.5.5 443` 返回 **0** —— 未认证时校园网对任意外网 TCP 也直接回
  SYN-ACK（透明劫持入口），"连得上"≠"通网"；`wget http://223.5.5.5/` 也返回 0，
  但内容是 265 字节的门户跳转页；
- 结论：`auth-wd` 每次 `net_ok` 都被判"网是好的"，永远不会进入重登分支。

**v45 修复**（`src/rootfs/init`）：

- `net_ok()` 去掉 `nc` TCP 探测，改为 **ping + HTTP 内容校验**：
  `wget -T 5` 拉 `msftconnecttest.com/connecttest.txt`（认特征串 `Microsoft Connect Test`）
  和 `captive.apple.com/hotspot-detect.html`（认 `Success`），劫持页 / 空文件 / 超时都不算通；
  探测文件按 `$$` 隔离（`/tmp/.netprobe.$$`）；两个端点已认证态实测均返回预期内容；
- 开机上行判定里"nc 连云端 9443 即通网"同样有假阳性（未认证时开机会误判已联网跳过重登），
  统一改用 `net_ok`；
- boot banner 改为 `v45 http-probe net_ok, cloud 9443`。
- 在线验证：在盒子上用 `iptables` 临时 DROP ICMP + 80 端口模拟断网，`probe_ok` 返回 1（断）；
  撤掉规则后返回 0（通）。

**版本台账**：

| 版本 | 大小 | md5 | 备注 |
|---|---|---|---|
| v43 | 6,047,488 | `A1D7354F38D70B5784E01C365A4B479E` | 让出 443 改连 9443 + DHCP 续租 |
| v44 | 6,047,592 | `515ac96400e233ff1be03367713f0108` | 探测硬超时 + dhcp 重拨清旧址（net_ok 假阳性） |
| **v45** | **6,047,792** | **`8fb52b3127d8d106d0529c4e290b406b`** | net_ok 改 HTTP 内容校验；cpio init md5 `5c15547a49781582995ef81b6b86362f` |

**正式上架**：2026-12-18 15:56 盒子在正式位置（7×24 供电与网络）上电，bootid `c5093c11`，v45 banner/内核 #59，24 秒内 DHCP `10.0.0.2` + `UPLINK OK`，16/16 入池并持续稳定；不再带 ESP32（串口调试通道随拆除，运行日志经 s1logd 回传云端）。
**当晚状态**：盒子当时跑着 v44 镜像、SD 卡仍是 v44（无法远程写卡）。为不让当晚再失联，
经串口在线贴了一个临时守护 `/tmp/authwd2.sh`（与 v45 同判据，落盘 `/tmp`，重启即失效），
并手工跑 `s1auth` 恢复入池（pool=16）。随后用户把 SD 卡交给本地读到，已写入 `F:\uImage_recovery`（回读 md5 `8FB52B3127D8D106D0529C4E290B406B` 一致，v44 备份为 `F:\bak\uImage_recovery.v44`）；插回盒子上电即跑 v45。

## 2026-12-19 · 日志回传冻结与 v46（在线热换 s1logd，镜像备好未刷卡）

**现象**：盒子本身在线稳定（janitor `alive=16`、心跳 uptime 连续、24h 无重启），
但云端收到的盒端日志在 **06:47:35**（seq=915）后冻结，`c5093c11-*.log` 的 mtime 停住；
relay 的 `s1log stats frames=915 hb=730` 恒定，只有心跳在走。

**根因**：init 的日志裁剪循环每 60s 做 `tail -c 32768 /tmp/s1.log > /tmp/s1.log.cut && mv -f cut /tmp/s1.log`，
`mv` 把路径换成了**新 inode**；而 `s1logd` 只 `fopen` 一次并一直持有旧 inode 的 `FILE*`，
旧文件不再增长 → 泵的 `pos == size` 永远成立，日志冻结（心跳/agent 连接是另一条路不受影响）。

**绕坑记录**：本机 uClibc 对 `/tmp`(tmpfs) 的 `stat(路径)` 返回 **`st_ino=0`**（交叉编译小测试实测），
只有 `fstat(已打开 fd)` 才给真 inode；所以 v46 用 `fstat` 旧 fd 看 `st_nlink==0` 判断文件被替换。

**v46 修复**（`src/agent/s1logd.c`）：
- 泵日志每轮 `fstat(fileno(g_lf))`，`st_nlink==0`（旧文件被 mv 掉）时重开 `/tmp/s1.log`，
  偏移对齐 `old_off - (old_size - new_size)`（新文件 = 旧文件尾部拷贝）并 clamp，已发过的尾巴不重发；
- 保留原地截断处理（`g_off > size` 归零重读）；`init` boot banner 改为 `v46 inode-aware logd, cloud 9443`。

**在线热换（v45 盒子未重启、未刷卡）**：经 VPS relay 转发 `127.0.0.1:19080` → 盒子 `s1shell`（裸 sh），
base64/gzip 分块上传 → `/tmp/s1logd.new` 校验 md5 → 覆盖 `/tmp/bin/s1logd`（备份 `/tmp/s1logd.v45.bak`）→
`kill $(cat /tmp/s1logd.pid)`，由 init 守护 60s 内自动拉起。新进程从 `/tmp/s1logd.state` 续接
bootid `c5093c11` / seq（916 起），云端日志恢复（mtime 16:32 更新，补回 916–1028 及后续新行）。
**inode 检测实测**：往 `/tmp/s1.log` 灌 32KB 触发裁剪（inode 948815→961158，大小 67KB→32.9KB），
新 s1logd 自动重开并继续回传（seq 延续到 1698，云端出现 16:54 的 `logd up=89922` 行）。
（注：大流量灌入会触发 256B/s 令牌桶，表现为暂停滞后，属预期节流。）

**版本台账**：

| 版本 | 大小 | md5 | 备注 |
|---|---|---|---|
| **v46** | **6,048,556** | **`e75ea407809df28a2d6d5ba4b0365329`** | s1logd 修 inode 换文件后日志冻结；init banner v46；cpio init md5 `d121e519e34fafbc2916e99b6381d861`、s1logd(未 strip) `079e07d17c69d9ce268e071710f2bcae`、热换用 strip 版 `1b3005aa373e482825670acd76fdf617` |

v46 镜像 `build/2026-12-06/uImage-v46.img` 已构建，**暂未写入 SD 卡**（用户近期不做刷写维护）。