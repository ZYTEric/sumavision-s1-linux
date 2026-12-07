# 已知坑与死路

按"别再试一次"的优先级排序。每一条都是实际撞过的墙。

## 一、时间基座：静态 uClibc 的时间/睡眠函数全部失效

这是本项目最贵的一课，前后烧掉六个镜像（v28 → v34）。

**现象**：`s1logd` 在单连接、单发送点、时钟正常、无重连的情况下，以
67–97 帧/秒狂发心跳；换成自观测行之后，变成每秒一条自观测行，15 秒写 100 KB。

**根因**：这块板子上，静态链接的 uClibc 里

```
gettimeofday()     返回成功但没写 struct（读到栈上垃圾，实测 -5.1e18）
clock_gettime()    同上
nanosleep()        立刻返回，不睡
select()/poll()    立刻返回，超时不生效
SO_RCVTIMEO        recv 永不返回
```

而**同一块板、同一个内核**上，动态链接的 busybox `sleep 2` 真的睡 2 秒。
所以内核没问题，坏的是我们链接的那层 libc。

**现行做法**：

```c
/* 时钟：只用 /proc/uptime，不用任何 libc 时间函数 */
static long long now_ms(void) { /* fscanf /proc/uptime 的 double × 1000 */ }

/* 睡眠：ARM EABI 直接发系统调用，绕开 libc */
register long r7 __asm__("r7") = 162;      /* __NR_nanosleep */
__asm__ __volatile__("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
```

并且**不要指望一次睡够**：实测每次 `nanosleep` 只给一个 tick（HZ=100 → 10ms）
就返回，所以睡眠实现是"拿 `/proc/uptime` 当截止钟，每次最多补 50ms，睡够为止"。

**判断手段**：`SIGSTOP` 冻住进程再对端看 `bytes_received` 增量，是唯一可信的
归因方法。`/proc/<pid>/io` 的 `wchar` 在多进程看护结构下极易量错对象。

## 二、SSH 隧道

dropbear 2016.74 的 KEX 收尾阶段固定卡死（服务端已发 `NEWKEYS`，客户端 6ms
后 RST）。故障早于认证，改密码无效。详见 `protocol.md`。

## 三、无线

- `ifconfig wlan0 hw ether` 被 8188eu 驱动**静默忽略**，只能在
  `insmod 8188eu.ko rtw_initmac=XX:...` 时传入
- WPA/WPA2 任何组合都失败（驱动从不上报 STA 关联事件），只能用开放网络
- `hostapd -B` 在这个 libc 环境失败，必须 `hostapd conf > log 2>&1 &`
- 这个驱动会进坏状态：热点仍广播、能关联，但 wlan0 丢掉 `192.168.4.1`、
  udhcpd 不应答、客户端落 169.254。此时只能断电重启

## 四、busybox 相关

- `nc` **没有 `-s`**（只有 `-i/-w/-l/-p/-f/-e`），无法把监听绑到指定地址 ——
  这就是自己写 `s1shell` 的原因
- `udhcpd` 默认 daemonize，`$!` 记到的是立刻退出的父进程，看护会每 60 秒
  再拉一个（一小时 60 个实例）。必须 `udhcpd -f`
- `( cmd & )` 里 `$!` 指向已退出的子 shell

## 五、其他死路

| 尝试 | 结果 |
|---|---|
| 用户态 `nandwrite` / `dd` 写 mtd2 | 必然写坏 boot 分区 |
| `kexec -e` | 厂商内核空实现 |
| glibc 静态二进制 | `FATAL: kernel too old` |
| 热插拔 SD | `mount: No such device`，必须冷启动 |
| `telnetd -l /bin/sh` | 走 pty 的通道无效 |
| qemu-arm-static 跑 dropbear | 不能作为判据 |

## 六、设计层面的教训

- **每次修复都要带自证日志**。`selftest`、`loops`、`stats` 这些不是装饰，
  是没有物理接触手段时的唯一眼睛。
- 判断"到底哪一侧在灌数据"时，别信单侧计数，要用 `SIGSTOP` 做归零实验。
- 无状态设计很香（断电即恢复出厂），但代价是**故障现场会一起消失**，
  所以必须把关键指标往外部推。
