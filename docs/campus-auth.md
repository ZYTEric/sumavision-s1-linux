# 校园网自动认证（SRun 门户）

这块板子最大的价值是"插电就能上网，不用人管"。前提是它能自己走完一遍
Portal 认证，并在掉线后自己恢复。这份文档说明协议、算法、守护策略和踩过的坑。

> 所有主机名、账号、MAC 在仓库里都是占位。`/etc/campus.conf` 不入库。

## 一、为什么需要它

SRun 门户是"先认证、后通网"：DHCP 照常发地址，但 eth0 拿到 IP 之前，
网关会把所有流量重定向到 Portal。认证成功后，BAS 侧建立一条会话，
键是 **IP + MAC + 账号** 三元组。

这台盒子根文件系统全在 RAM，每次上电 IP 都会变（DHCP 池轮转），
而盒子的 MAC 是固定的（`/etc/uplink-mac`）。所以：

- MAC 固定 → 无感知（MAC 认证）有机会命中
- IP 每次变 → 会话必须每次重新建立

这两点决定了守护逻辑的形状：**优先试无感知，miss 再走账密，失败退避**。

## 二、认证协议

三个 CGI，全部 GET，返回 `cb({...})` 形式的 JSONP。

### 1. 取质询

```
GET /cgi-bin/get_challenge?callback=cb&username=<u>&ip=<ip>
```

响应里 `challenge` 字段是一串随机 token，本次登录的所有哈希都用它做密钥。

### 2. 登录

```
GET /cgi-bin/srun_portal?callback=cb&action=login
    &username=<u>&password={MD5}<hmd5>&ac_id=<ac>&ip=<ip>
    &n=200&type=1&info=<i>&chksum=<chksum>
```

各字段的算法（`s1auth.c` 里逐字节对齐了门户 JS）：

| 字段 | 算法 |
|---|---|
| `hmd5` | `HMAC-MD5(key=token, msg=password)` 的十六进制 |
| `info` | `{SRBX1}` + 自定义字母表 base64( XXTEA( json , key=token ) ) |
| `i` 里的 json | `{"username":u,"password":p,"ip":ip,"acid":ac,"enc_ver":"srun_bx1"}`，**password 是明文** |
| `chksum` | `sha1(token+u+token+hmd5+token+ac+token+ip+token+n+token+type+token+i)` |

几处反直觉的地方：

- **`password` 参数带 `{MD5}` 前缀，值却是 HMAC 而不是裸 md5**。门户 JS 里
  写的是 `md5(password + token)`，实际服务端认的是 `HMAC-MD5(token, password)`。
  两个都给过，只有 HMAC 这一支在本校门户上返回成功。
- **`info` 里放明文密码再加密**，`password` 参数只是外层校验。
- **base64 不是标准字母表**，是门户 JS 自带的一串乱序表；用标准实现必错。
- **`ecode==0` 不代表成功**。账号信息错时 `ecode` 依然是 0，必须同时看
  `error` 字段：`auth_info_error` / `ip_already_online_error` / `成功`。

### 3. 查会话

```
GET /cgi-bin/rad_user_info?callback=cb          # 有时带 &ip=<ip>
```

返回当前会话的 `add_time`、`online_ip` 等。代码用它做两件事：

- 判断"到底是不是没认证"（`not_online_error` 说明没会话）
- 记录会话起点，确认重登后 `add_time` 是否真的翻新

## 三、无感知认证（MAC 认证）

```
GET /srun_portal_pc?ac_id=<ac>&theme=pro
```

只带 `User-Agent` 发一次 GET，不带任何凭据。命中条件是这台 MAC 在服务端的
**无感知记忆池**里。记忆池的规则不是"最近登录过的所有设备"，而是
**最后两个成功登录的 MAC，FIFO**：

- 账号最大同时在线设备 = 2，第 3 台登录会顶掉最老的那台（不是拒绝）
- 无感知池同步按队列滚动

所以"盒子常驻无感知"这件事本身不成立——它会被别的设备挤出去。
正确口径是：**盒子自己维持认证，别人抢槽位**。

## 四、守护逻辑（`/init` 里的 auth-wd）

```
每 15 s 一次：
  net_ok?  → 有网，什么都不做
  连续 30 s 没网 → 才开始怀疑是认证问题
       portal_ok?  → 门户都不可达，说明是链路/DNS 问题，不打 BAS，直接跳过
       是 → portal_macauth()     # 无感知，便宜
            miss → portal_reauth() # 账密，贵
            两条都失败 → 退避 60 / 120 / 300 / 600 s（封顶）
```

三个设计要点：

1. **`net_ok` 不碰自家 VPS**。先 `ping 223.5.5.5`、`ping 1.1.1.1`，都不通时用
   `wget -T 5` 拉两个 captive 探测端点并校验内容（`msftconnecttest.com/connecttest.txt`
   认 `Microsoft Connect Test`，`captive.apple.com/hotspot-detect.html` 认 `Success`）。
   校园网未认证时对任意外网 TCP 也会回 SYN-ACK 并塞门户跳转页，只测 TCP 连通或只看
   HTTP 200 都会把"没通网"误判成"通网"（v44 的 `net_ok` 假阳性），所以必须看内容。
   不用自家服务器当判据：服务器一维护就会被误判成"网断了"，然后去无意义地重登。
2. **门户可达性门禁**。拔网线 1 分钟时，`net_ok` 必然失败，但会话其实还在
   （实测 `add_time` 一分钟没变）。没有门禁的话，守护会对着不可达的门户
   连打三次登录，白撞 BAS 还可能触发服务端限流。加了 `portal_ok()`
   之后，断链期间只留一行 `portal unreachable -> skip re-auth`。
3. **退避是单调递增到封顶**，不是"失败三次冷却两分钟"。旧实现 FAILN 清零
   后会空转上百秒，这是被实测抓出来的。

## 五、配置

`/etc/campus.conf`（不入库，模板见 `etc/campus.conf.example`）：

```
CAMPUS_USER=<账号>
CAMPUS_PASS=<密码>
CAMPUS_PORTAL=<门户 ip>    # 门户地址，通常是内网 IP；portal_ok/portal_macauth 探测和 s1auth -H 都用它
CAMPUS_AC=<ac_id>          # 门户站点的接入点编号，各校不同
```

`/etc/uplink-mac` 决定 eth0 的 MAC。它在"借用已认证设备会话"的场景里有用，
但是否合规取决于所在网络的管理规定，见 readme 的安全说明。

## 六、排错清单

| 现象 | 原因 |
|---|---|
| `AUTH fail ecode=0 error=auth_info_error` | 账号/密码错，或 `info` 里的 json 字段拼错 |
| `AUTH fail ecode=0 error=ip_already_online_error` | 该 IP 上已有会话，先查 `rad_user_info` |
| `BAS respond timeout` / `no_response_data_error` | 短时间内重复登录被挡，需要冷却 20–60 s |
| 登录返回成功但 `rad_user_info` 还是 `not_online_error` | 设备槽位满了（2 台），新会话被顶替 |
| 认证成功 8 秒后整机静默 | 是老内核的控制台 bug，不是认证问题，见 `pitfalls.md` |
| 有 IP 但 ping 不通、门户也超时 | 链路问题，不是认证问题，先看交换机/网线 |

## 七、实测记录（节选）

- 首次上机即认证通过，`add_time` 此后跨 6 次重启未变（会话按 MAC 复用）
- 拔线 60 s：会话不注销；插回后 `ping` 5–6 ms 自动恢复，没有多余重登
- 连续快速重登：第 3 次开始被 BAS 挡，必须冷却
- 账号 2 台设备满时：登录 `ecode=0` 但没拿到会话，这就是"假成功"的来源
