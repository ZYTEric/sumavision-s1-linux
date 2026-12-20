# 日志通道（S1LOG）

盒子是无状态的，日志放 `/tmp`，**一断电就没了**。这个通道就是为了解决"出事
之后什么都没有"。2026-12-07 那次 30 分钟全量掉线，事后连根因都查不到，直接
促成了这套设计。

## 传输

盒子另开一条 9443 连接，与业务连接池互不干扰：

```
S1LOG 1 <magic> <token> <bootid>\n      → 服务端 OK
L <seq> <原始日志行>\n                   → 服务端 A <seq>
H <uptime_s> <alive> <mac> <wlan> <down_s> <restarts> <0>\n
```

- `bootid` 8 位十六进制，每次开机随机生成；服务端按 bootid 分文件
- `seq` 在同一次开机内**必须单调递增**，重连不许归 1（服务端用
  `<bootid>.seq` 持久化游标，`seq <= last_seq` 会被丢弃）
- `H` 帧必须**恰好 7 段**，且第 4 段（`p[3]`）是带冒号的 MAC ——
  服务端直接拿它当落盘文件名的一部分，写错字段整条心跳被丢

## 流量预算

| 项 | 值 |
|---|---|
| 常态正文 | < 3 B/分钟（约 40 KB/天） |
| 令牌桶 | 2 KB 桶 / 256 B/s 填充 |
| 每 6 小时 | 128 KB 软门槛（越过只发 W/E） |
| 每 24 小时 | 512 KB 硬上限（只发 E） |
| 心跳 | 常态 120 秒一条；状态越界 10 秒一条；每分钟硬上限 7 条 |

服务端另有一层兜底：同 bootid 10 秒内只落一条心跳，字段变化允许 3 秒一条，
更密的帧直接吸收并计入 `hb_skipped`。

## 服务端落盘

```
/var/log/s1/box/<bootid>-<ethmac>.log    正文，4 MB 轮转，留 5 份
/var/log/s1/box/<bootid>.hb              心跳，256 KB 轮转，留 2 份
/var/log/s1/box/<bootid>.seq             去重游标
```

每 300 秒打一行统计，这是运维最该看的东西：

```
s1log <bootid> stats frames= hb= hb_skipped= dropped= seq=
```

- `hb_skipped` 非 0 → 盒子在超频发心跳
- `dropped` 非 0 → 盒子在灌正文（或令牌桶算错）
- `frames` 正常应与正文行数接近

## 服务端日志的运维

- relay 自身日志 `/var/log/s1relay.log` 由 `/etc/logrotate.d/s1relay` 轮转
  （配置模板见 `src/server/s1relay.logrotate`：`su root syslog`、`daily`、`maxsize 10M`、
  `rotate 5`、`compress`、`copytruncate`、`missingok`、`notifempty`）。
  `copytruncate` 不需要重启 relay，也不改文件属主；`su root syslog` 不能省
  （`/var/log` 属组是 `syslog` 775，否则会被 logrotate 跳过）。
- 盒子日志用 `src/server/s1logq` 查：`list / tail <bootid|mac> [n] / grep <kw> / hb / dead`。

## 盒子侧的自证

`s1logd` 每 60 秒往日志里写一行自观测，会随正常日志一起回传：

```
I logd up=504 loops=3980 hb=5 sent=1995 seq=29 rate=256
```

`loops` 是最重要的指标：正常应稳定在 **8 次/秒**（500/分钟）。如果看到
2900/分钟，说明睡眠失效了 —— 详见 `pitfalls.md` 里的时间基座一节。
