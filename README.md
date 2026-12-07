# S1 Linux —— 给数码视讯 S1（AML8726-M3）机顶盒的非官方 Linux 固件

一块 2012 年前后的有线电视机顶盒，改用 SD 卡引导的 Linux，全部跑在内存里，
断电即恢复出厂。开热点、走有线、反向穿到公网 VPS，当一台放在校园网里的小服务器用。

- 硬件：[`docs/hardware.md`](docs/hardware.md)
- 构建与刷写：[`docs/build.md`](docs/build.md)
- 反向通道协议：[`docs/protocol.md`](docs/protocol.md)
- 日志通道：[`docs/log-channel.md`](docs/log-channel.md)
- 踩过的坑（结论版）：[`docs/pitfalls.md`](docs/pitfalls.md)
- 试错台账（过程版）：[`archive/trial-and-error.md`](archive/trial-and-error.md)

---

## 当前状态

最后验证：2026-12-07，镜像 `uImage-v34.img`（6,006,512 B，md5
`5174aed771a8a115b7feecf3055de20c`），真机连续运行超过 40 分钟。

| 指标 | 实测 | 说明 |
|---|---|---|
| 心跳间隔 | 120.0 秒 | 5 条/10 分钟，`up=24/144/264/384/504` |
| 睡眠自检 | `sleep200=1000 sleep500=500` | 请求 200ms 实睡 1000ms，仅冷路径一次 |
| 主循环频率 | 500 次/分钟 | `loops` 每分钟精确 +500 |
| 正文流量 | 30 行 / 1.7 KB / 9.5 分钟 | |
| 服务端计数 | `hb_skipped=0 dropped=0` | 无超频、无灌数据 |
| 序号 | `seq` 单调递增，无重复行 | 重连不回退 |

一句话：**日志通道与心跳节拍已经完全正常**。之前每分钟几千行的洪流，
根因是静态 uClibc 的时间函数在这块板子上失效，详见 `docs/pitfalls.md`。

## 它现在能做什么

| 能力 | 状态 |
|---|---|
| 从 SD 卡引导（不碰 NAND） | ✅ |
| 根文件系统全在 RAM，断电即复位 | ✅ |
| 有线 DHCP 上网（可借用已认证设备的 MAC） | ✅ |
| 开放热点 `S1-Linux`，`192.168.4.1`，DHCP 池 `.100–.200` | ✅ |
| 反向通道：盒子主动连云 443，云端拿到 `19080/19081/19082` 三个入口 | ✅ |
| 日志上云：正文 + 心跳 + 每 5 分钟计数 | ✅ |
| HDMI 控制台（`console=tty0`，不静屏） | ✅ |
| 断电安全（`s1-poweroff` 先 sync 再 `poweroff -f`） | ✅ |
| WiFi 客户端模式（连上游热点） | ❌ 驱动不支持 |
| 板上按键 / RTC | ❌ 硬件没有 |
| 任何形式的本地加密或鉴权 | ❌ 有意不做，全部在云端 |

## 系统结构

```
上电 → SPI NOR U-Boot → SD 卡 FAT 分区里的 uImage_recovery → 0x80008000
     → zImage + 内嵌 initramfs
     → /init
        ├─ 挂 proc/sys/dev，起 syslog 环形缓冲（/tmp/s1.log）
        ├─ insmod 8188eu.ko rtw_initmac=<wifi-mac>
        ├─ udhcpc 走 eth0（MAC 来自 /etc/uplink-mac）
        ├─ hostapd + udhcpd -f 起热点
        ├─ s1shell 127.0.0.1 2325     ← 云端 19080 的落点
        ├─ /bin/tunnel.sh（旧方案，现已由 s1agent 取代）
        ├─ s1agent  → 向云端 443 建 WORKERS 条待命连接
        └─ s1logd   → 向云端 443 建 1 条日志连接
```

设计上有三条硬约束，代码里到处能看到它们的影子：

1. **不写盘**。根文件系统是 initramfs，`/tmp` 在内存里，SD 只读挂载。
   好处是永远不会写坏文件系统，代价是故障现场会随断电消失 —— 所以有了日志通道。
2. **不在盒子上做安全**。没有加密、没有账号、热点开放。所有认证、访问控制、
   审计都在云端那台机器上做。
3. **不用 libc 的时间函数**。这块板子的静态 uClibc 时间/睡眠实现是坏的，
   全部改用 `/proc/uptime` + ARM 内联 `svc 0`。

## 快速开始

```bash
# 1. 准备（一次）
git clone <this-repo> s1 && cd s1
#    内核源码树放在任意位置，下面用 $KSRC 指代

# 2. 编译
./tools/build.sh "$KSRC"
python3 tools/mk-uimage.py "$KSRC/arch/arm/boot/zImage" uImage.img 0x80008000

# 3. 写卡（FAT32，文件名必须是 uImage_recovery）
#    Windows: 见 tools/flash.ps1，务必 WriteThrough + Flush(true) 后再弹出

# 4. 配置：模板里故意没有值，自己生成
cp src/rootfs/etc/s1agent.conf.example <rootfs>/etc/s1agent.conf
printf 'MAGIC=%s\nTOKEN=%s\nWORKERS=16\n' "$(openssl rand -hex 8)" "$(openssl rand -hex 12)" \
  >> <rootfs>/etc/s1agent.conf
cp src/rootfs/etc/uplink-mac.example   <rootfs>/etc/uplink-mac   # 填要借用的 MAC
cp src/rootfs/etc/wifi-mac.example     <rootfs>/etc/wifi-mac

# 5. 断电状态下插卡、上电。约 40–60 秒后开始回池
```

云端侧需要一个能接受 `HELLO/T/P` 协议的对端。`src/server/s1relay.py` 是本项目
自用的参考实现（纯 Python，无第三方依赖），凭据全部走环境变量，不含任何硬编码密钥。

## 仓库结构

```
.
├── readme.md
├── LICENSE
├── docs/
│   ├── hardware.md        硬件、启动链、存储布局
│   ├── build.md           工具链、编译、写卡、校验
│   ├── protocol.md        HELLO/T/P 反向通道协议与 443 分流
│   ├── log-channel.md     S1LOG 日志通道、预算、服务端落盘
│   └── pitfalls.md        已知坑与死路（结论版）
├── src/
│   ├── rootfs/
│   │   ├── init           initramfs 的 init（开机编排，460 行 sh）
│   │   ├── etc/           hostapd / udhcpd / passwd / *.example
│   │   └── bin/           s1-poweroff, s1-reboot
│   ├── agent/
│   │   ├── s1agent.c      反向通道客户端（待命池 + 隧道）
│   │   ├── s1logd.c       日志上行（正文 + 心跳 + 自观测）
│   │   └── s1shell.c      绑地址的裸 TCP shell（busybox nc 没有 -s）
│   └── server/
│       └── s1relay.py     服务端参考实现
├── tools/
│   ├── build.sh           内核 + initramfs 构建
│   ├── mk-uimage.py       uImage 打包（含 hcrc/dcrc）
│   ├── flash.ps1          写卡 + 校验 + 强制弹出
│   └── boxsh.ps1          从本机经云端进盒子 shell
└── archive/
    └── trial-and-error.md  试错台账：两天里所有走不通的路
```

## 安全说明（重要）

这份固件**故意不含任何加密和本地鉴权**，这是设计而非疏漏：

- 热点开放，任何能收到信号的人都能连上，也能访问 `192.168.4.1`
- 盒子上没有密码、没有密钥交换、没有 TLS
- 所有对外暴露都靠云端那台机器：只监听 443，按首字节分流，凭 `MAGIC` + `TOKEN`
  识别盒子；运维入口只绑 `127.0.0.1`

**因此，在把这份镜像拿去用之前，请自己生成一对 `MAGIC`/`TOKEN`**。
仓库里的模板刻意留空，不要复用任何教程里的示例值 —— 那等于把盒子的反向通道交给别人。

仓库里**不包含**任何真实凭据、私钥、主机密钥、真实 MAC 与云端地址，
相关位置全部是空的 `.example` 占位。

另外，`uplink-mac` 机制是"借用一台已通过 Portal 认证的设备的 MAC 来复用它的
会话"。这在技术上成立，但**是否合规取决于你所处网络的管理规定**，请自行判断。
本项目不对这种用法背书。

## 已知限制

- 只有单核 Cortex-A9、536 MiB 可用内存，不要指望跑重负载
- 内核 2.6.34，任何现代用户态（glibc）都跑不了，只能静态 uClibc
- 8188eu 是 2011 年的厂商驱动，进坏状态后只能断电
- 没有 RTC，系统时间永远是 1970；依赖时间的逻辑必须用 `/proc/uptime`
- 无状态意味着每次开机 `bootid` 都变，云端日志按 bootid 分文件

## 许可

MIT，见 `LICENSE`。

内核源码来自 Amlogic 的 GPL 释放，其许可证以原发布为准；`src/` 下本项目的
用户态代码与脚本为 MIT。

---

# 附录：工作记录

从"这是台什么机器"到"v34 稳定运行"，两天。下面按时间线摘录整理。
所有失败尝试的完整过程记在 [`archive/trial-and-error.md`](archive/trial-and-error.md)，
那一份比这里有用——里面全是"看起来该成功但就是不成"的路。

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
  把根因、证据与三条教训写了进去
- 排除一个误报：`udhcpd gone` 只出现在旧 bootid 的日志里，当前 boot 的行为 0，
  内存中只有 1 个 `-f` 实例

## 三条教训

1. **单侧计数不能作为归因依据**。`wchar`、日志行数、`bytes_received` 都可能
   因为看护结构、轮转、重复解析而失真。`SIGSTOP` 做归零实验才是硬证据。
2. **每层修完都要带自证**。`selftest`、`loops`、`stats` 这三样如果一开始就有，
   这个 bug 大概只需要两个镜像而不是六个。
3. **平台级异常要先证伪"平台是好的"**。花在 dropbear、select、socketpair 上的
   时间，本质都是先假设 libc 正常。一个 20 行的 `sleep` 对照实验能省一整天。
