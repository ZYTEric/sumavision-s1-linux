# s1_serial_sniffer — 给盒子串口配的 ESP32-S3 黑匣子

盒子挂死时，它自己的网络、日志通道、HDMI 现场会同时消失，事后什么都查不到。
这块 ESP32 只干一件事：把 4pin 调试口的话原样记下来，带时间戳、环形缓冲，
用自己的热点让你随时用浏览器翻看。**不改盒子，不参与启动，纯旁路。**

## 接线

盒子 4pin 调试口（丝印 GND / RX / TX / 3.3V）到 ESP32-S3：

| 盒子 | ESP32-S3 | 说明 |
|---|---|---|
| GND | GND | 必须共地，线尽量短 |
| TX | GPIO17 | 只收；串一个 1kΩ 更保险 |
| 3.3V | 3V3 | 供电，见下一节 |
| RX | GPIO18 | 可选；`ALLOW_TX=1` 时用于 `/tx` 与云端 `s1esp` 命令 |

只接前两根（GND + 盒子 TX）也能看到全部日志；接 3.3V 是为了省掉一根电源线。

## 供电：这是唯一需要小心的地方

这块 3.3V 是从盒子板上取的，电流预算未知。ESP32-S3 发射瞬间有 300mA 级尖峰，
可能把盒子或 ESP 自己拉挂——那就等于用一个新故障去调查旧故障。

1. 3V3 与 GND 之间并 **470µF 电解 + 100nF 陶瓷**，尽量贴近 ESP 的 3V3 脚；
2. 固件默认把发射功率压到 8.5dBm。若发现"ESP 一发射、盒子就重启"，把
   `WIFI_TX_POWER` 改成 `WIFI_POWER_2dBm`；
3. 有条件就用充电宝单独给 ESP 供电。多这点麻烦换来一个能力：**盒子掉电时 ESP
   还活着**，能把"断电时刻"和断电前的最后一行都记下来——这是夜间断电唯一可抓的证据。

上电顺序无所谓：ESP 从头启动约 300ms，若盒子同时上电，U-Boot 最开始几十毫秒
可能漏掉；要抓完整的 U-Boot，让 ESP 先上电（充电宝），再给盒子上电。

## Arduino IDE 设置

- 开发板：`ESP32S3 Dev Module`
- Flash Size：`16MB`
- PSRAM：`OPI PSRAM`（N16R8 是 OPI，选错会只剩内部 256KB 缓冲）
- Partition Scheme：`16M Flash (3MB APP/9.9MB FATFS)` 或 `Huge APP`
- USB CDC On Boot：`Enabled`（这样 `Serial` 走 USB，台面上能同时看一份）
- Port：选板子的 USB 口，正常上传即可

核心版本 2.0.x 和 3.x 都能编，代码只用 core 自带库（WiFi / WebServer / LittleFS /
ESPmDNS），不需要装任何第三方库。

## 用起来

1. 上电，电脑连热点 `S1Sniffer`（密码 `s1debug123`，固件里可改；改成空串就是开放）。
2. 浏览器开 `http://192.168.44.1/` —— 页面每 1.5 秒刷新状态和最后 260 行。
3. 盒子挂了也照样能进：热点和 HTTP 全在 ESP 上，跟盒子网络无关。

### 端点

| 路径 | 作用 |
|---|---|
| `/` | 自带页面：状态条 + 实时尾部 |
| `/status` | JSON：uptime、累计字节、行数、60 秒平均速率、最后字节距今多久、是否静默、启动次数、堆/PSRAM、重置原因 |
| `/tail?n=200` | 最后 N 行文本 |
| `/raw?from=<abs>` | 从绝对偏移取原始字节，响应头带 `X-From` / `X-Total`，可增量拉 |
| `/raw?dl=1` | 整个窗口下载成文件 |
| `/boots` | 记到的启动点（U-Boot / Linux version），JSON |
| `/boot?id=0&bytes=65536` | 第 N 次启动之后的一段，用来单看某次引导 |
| `/clear` | 清空缓冲（会把 abs 归零，增量拉取的客户端要重新开始） |
| `/tx?c=...` | 往盒子敲字，默认 403，需把 `ALLOW_TX` 改成 1 |

## 它到底能证明什么

这个工具的价值不在"看日志"，在**区分三种停机**：

| 现象 | 含义 |
|---|---|
| 串口有字、但盒子网络没了 | 内核在跑，某条链（8188eu / hostapd / agent）死了 |
| 串口突然彻底静默，ESP 还活着 | 内核挂了或掉电（看是否随后出现 U-Boot） |
| 串口静默、ESP 也重启了（`reset:"brownout"`） | 整条 3.3V 被拉掉，供电问题 |

最后一条尤其有用：ESP 的 `reset` 字段是 brownout，就说明不是盒子软件崩，是电掉了。

## 云端回传（MQTT，2026-12-18 起）

测试工位上盒子每天 6:00–23:00 上电、人不在现场，所以让 ESP32 兼职一条远程通道：
ESP32 以 STA 身份连宿舍 WiFi（光猫全天供电，自动重连），联网后连 VPS 的 mosquitto，
**上行推串口日志、下行收远程串口命令**。热点 `S1Sniffer` 与网页端点照旧，互不影响。

- 凭据不在仓库里：`src/secrets.h`（已在 `.gitignore`）定义 `STA_SSID / STA_PASS /
  MQTT_USER / MQTT_PASS`；没有这个文件也能编译（只是云端功能空转，`/cloud` 显示未配置）。
- 协议：手写最小 MQTT 3.1.1，QoS0，keepalive 60s（25s 发 PINGREQ），断线 5→10→20→30s 退避重连。
- 主题：`s1/esp32/log`（ESP32 → 云，串口原始字节，按行切块 ≤900B，启动/上线/静默等标记行也走这里）；
  `s1/esp32/cmd`（云 → ESP32，负载直接写进盒子串口，末尾自动补 `\n`）。

### VPS 侧（一次性，已部署）

| 位置 | 作用 |
|---|---|
| `/etc/s1/esp32.env` | `S1ESP_USER=s1esp` / `S1ESP_PASS=<随机口令>`（640 root:ZYTEric） |
| mosquitto 用户 `s1esp` | `mosquitto_passwd -b /etc/mosquitto/passwd s1esp <口令>`，监听 1883 |
| `s1esp-log.service` | `stdbuf -oL mosquitto_sub -t s1/esp32/log -F %p -N` → 追加写入 `/var/log/s1/esp32.log` |
| `/usr/local/bin/s1esp` | `s1esp '<命令>'` → `mosquitto_pub -t s1/esp32/cmd`（需 sudo 或可读 env） |

### 日常用法

```sh
# 在 VPS 上发一条串口命令给盒子（等价于之前的 /tx）
sudo s1esp 'cat /tmp/s1.log | tail -30'
sudo s1esp 'ifconfig eth0'

# 看 ESP32 回传的串口日志
tail -n 200 /var/log/s1/esp32.log
```

ESP32 侧状态可查 `http://192.168.44.1/cloud`：
`{"wifi_connected":true,"sta_ip":"...","rssi":-30,"mqtt":true,"sent":..,"total":..,"cmds":..}`。

## 已知边界

- 只有 2MB 环形缓冲（PSRAM），满 2MB 覆盖最旧。按 115200 满速约 11.5KB/s 算，
  约 3 分钟满载；正常空闲日志能存几小时。
- 时间戳是 ESP 自己的 `millis()`，断电归零，跨夜没有绝对时间。要绝对时间得加 NTP，
  但校园网要 Portal 认证，ESP 上不了外网，所以没做。
- 不支持 HTTPS / 认证，热点范围内的任何人都能看日志。仅限调试期使用。
- `/last.log` 快照只在"静默"和"每 10 分钟"两种时机落盘，用来扛住"还没取就断电"。
