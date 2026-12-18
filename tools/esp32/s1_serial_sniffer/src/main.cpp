// 自动生成，勿直接编辑：源头是上一层的 s1_serial_sniffer.ino（Arduino IDE 用的那份）
#include <Arduino.h>
/*
 * s1_serial_sniffer.ino
 * ---------------------------------------------------------------------------
 * 用途：把 SUMAVISION S1 的 4pin 调试口（115200 8N1）当成一根被监听的线，
 *       用 ESP32-S3 做一台独立的"黑匣子"：不间断收串口、带时间戳、环形缓冲，
 *       通过自带热点用浏览器读日志。
 *
 * 为什么是独立设备：盒子挂死时它自己的网络、日志通道、HDMI 现场全部一起消失。
 *       ESP32 只要还有电，就能把"挂死前最后几百行"留住，并且能明确区分
 *       "盒子掉电"（串口彻底静默，且 ESP 自己也被拉掉）与
 *       "盒子还活着但某条链死了"（串口继续吐字，网络没了）。
 *
 * 不改盒子、不碰固件、不参与启动，纯旁路监听。
 *
 * 板子：ESP32-S3-N16R8（16MB Flash / 8MB OPI PSRAM）
 * IDE ：Arduino IDE 2.x + esp32 core 2.0.x 或 3.x
 *       开发板      = "ESP32S3 Dev Module"
 *       Flash Size  = 16MB
 *       PSRAM       = OPI PSRAM
 *       Partition   = "16M Flash (3MB APP/9.9MB FATFS)" 或 "Huge APP"
 *       USB CDC On Boot = Enabled（这样 Serial 打到 USB，方便台面上调试）
 *
 * 接线（盒子 4pin：GND / RX / TX / 3.3V）
 *       盒子 GND  -> ESP GND        （必须共地，且尽量短）
 *       盒子 TX   -> ESP GPIO17     （只收不发；串一个 1k 更保险）
 *       盒子 3.3V -> ESP 3V3        （供电，见下面"供电"警告）
 *       盒子 RX   <- ESP GPIO18     （可选，默认不接；见 ALLOW_TX）
 *
 * 供电警告：
 *   这颗 3.3V 是从盒子板上取的，电流预算未知。ESP32-S3 在 WiFi 发射瞬间
 *   有 300mA 级尖峰，可能把盒子（或 ESP 自己）拉挂。因此：
 *     1) 3V3/GND 之间并 470uF 电解 + 100nF 陶瓷，尽量靠近 ESP 的 3V3 脚；
 *     2) 默认把发射功率压到 8.5dBm，若发现盒子随 ESP 发射而重启，改成
 *        WIFI_POWER_2dBm；
 *     3) 想更稳就用充电宝单独给 ESP 供电——顺带还能在盒子掉电时继续活着，
 *        把"掉电时刻"也记下来（这是唯一能抓到夜间断电事件的办法）。
 */

#include <WiFi.h>
#include <WiFiClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <esp_system.h>
#include <esp_heap_caps.h>

// 本地凭据放 src/secrets.h（已 gitignore，开源仓库不含真密码）
// 里面定义了 STA_SSID / STA_PASS / MQTT_USER / MQTT_PASS
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef STA_SSID
#define STA_SSID ""
#endif
#ifndef STA_PASS
#define STA_PASS ""
#endif
#ifndef MQTT_USER
#define MQTT_USER "s1esp"
#endif
#ifndef MQTT_PASS
#define MQTT_PASS ""
#endif

// ============================ 用户配置 ============================

#define UART_RX_PIN     17          // 接盒子 TX
#define UART_TX_PIN     18          // 接盒子 RX（默认不用）
#define BOX_BAUD        115200

#define RING_BYTES      (2u * 1024u * 1024u)   // 环形缓冲，放 PSRAM
#define TS_STEP         128                    // 每 128 字节记一个时间戳

#define AP_SSID         "S1Sniffer"
#define AP_PASS         ""           // >=8 位；想开放就改成 ""
#define AP_CHANNEL      11                     // 盒子热点 S1-Linux 实测在信道 6，必须错开，否则两个 AP 互相压制
#define AP_IP_STR       "192.168.44.1"         // 别用 192.168.4.1，那是盒子的

// 可选：让 ESP 同时加入宿舍 WiFi（"Genshin Impact"，光猫全天供电），
// 联网后通过 MQTT 把串口日志回传到云服务器，并接收远程发来的串口命令。
// SSID/密码在 src/secrets.h 里，不入库。
#define CLOUD_ENABLE        1
#define MQTT_HOST           "49.232.244.212"
#define MQTT_PORT           1883
#define MQTT_TOPIC_LOG      "s1/esp32/log"
#define MQTT_TOPIC_CMD      "s1/esp32/cmd"
#define MQTT_KEEPALIVE_S    60
#define CLOUD_LOG_CHUNK     900          // 每次 MQTT 发布的最大字节数
#define CLOUD_WIFI_RETRY_MS 10000UL      // STA 掉线后重试间隔

#define WIFI_TX_POWER   WIFI_POWER_19_5dBm     // 现在 ESP 由 USB 独立供电，不再靠盒子 3.3V，可以用满功率

#define SILENCE_MS          60000UL            // 超过这么久没字节 -> 判定静默
#define MAX_BOOTS           8                  // 最多记几次启动
#define SNAPSHOT_ENABLE     1                  // 把现场落一份到 Flash
#define SNAPSHOT_PERIOD_MS  600000UL           // 10 分钟落一次
#define SNAPSHOT_BYTES      (32u * 1024u)      // 每次落最后 32KB
#define ALLOW_TX            1                  // 1 = 允许 /tx 往盒子敲命令
#define MIRROR_USB          1                  // 1 = 同时打到 USB 串口

// ---------------- 带外看门狗（继电器） ----------------
// 【当前状态：暂停 / RELAY_ENABLE=0】
// 用户决定不引入面包板和额外布线，ESP32 只做纯辅助调试（串口黑匣子），
// 不承担任何对盒子的动作。RELAY_ENABLE=0 时整套状态机短路，GPIO4 不输出任何东西，
// 只保留 /wd 端点显示 relay_enable=false，方便以后想接时一眼看出没启用。
//
// 若以后恢复：硬件为 1 路 5V 光耦隔离继电器模块，高电平触发，负载侧走 **常闭 NC**：
//   DC5V+ -> COM ，NC -> 盒子 5V 输入 ，DC5V- 直连
// "不吸合 = 盒子有电"，只有 ESP 主动吸合才断电。失效安全：
// ESP 崩溃/复位/USB 被拔时 GPIO 复位为高阻，靠 10k 下拉到 GND，继电器释放，盒子照常供电。
// 控制侧：VCC->ESP 5V(VBUS)  GND->ESP GND  IN->GPIO4（IN 与 GND 间 10k 下拉）
// 接好后把下面两个宏改成 1 重新烧录即可，其余逻辑不用动。
#define RELAY_ENABLE        0                  // 1 = 启用继电器看门狗；0 = 纯观测，不动盒子
#define PROBE_ENABLE        0                  // 1 = 主动发探针探测 shell；0 = 完全被动监听
#define RELAY_PIN           4
#define RELAY_ACTIVE_HIGH   1                  // 1 = 高电平吸合（光耦模块常见默认）
#define POWER_OFF_MS        5000UL             // 断电保持时长
#define BOOT_WAIT_MS        300000UL           // 上电后等 "boot complete" 的窗口
#define BOOT_PROBE_AT_MS    45000UL            // 窗口内先探一次，覆盖"ESP 上电晚于盒子"
#define PROBE_PERIOD_MS     300000UL           // 健康模式探针间隔
#define PROBE_TIMEOUT_MS    12000UL            // 单次探针等回显上限
#define PROBE_FAIL_MAX      4                  // 连续几次探针失败才断电
#define BOOT_FAIL_MAX       3                  // 连续几次启动失败就放弃自动重启
#define PROBE_TOKEN         "S1WDOK"           // 探针标记，必须出现 2 次（命令回显+执行输出）

// ==================================================================

static uint8_t*  gRing       = nullptr;
static size_t    gCap        = 0;
static uint64_t  gTotal      = 0;      // 累计写入字节数（单调，abs 坐标）

static uint32_t* gStamp      = nullptr;
static size_t    gStampCap   = 0;
static uint64_t  gStampCount = 0;      // 已写时间戳个数

static uint64_t  gLines      = 0;
static uint32_t  gLastBoxMs  = 0;      // 最后一次"盒子来字节"的时刻
static bool      gSilent     = false;
static uint32_t  gSilenceMs  = 0;

static uint16_t  gRate[60];            // 最近 60 秒每秒字节数
static int       gRateIdx    = 0;
static uint32_t  gRateTickMs = 0;
static uint32_t  gSecBytes   = 0;

static char      gLine[256];           // 仅用于识别启动标记
static size_t    gLineLen    = 0;
static bool      gLineReady  = false;

struct BootRec { uint64_t abs; uint32_t ms; char label[20]; };
static BootRec   gBoots[MAX_BOOTS];
static int       gBootN      = 0;
static int       gBootHead   = 0;
static uint32_t  gLastBootMs = 0;

static uint64_t  gLastSnapTotal = 0;

// ---------------------------- 看门狗状态 ----------------------------

enum WdState { WD_BOOTWAIT, WD_HEALTHY, WD_GIVENUP };

static WdState   gWd          = WD_BOOTWAIT;
static uint32_t  gWdSince     = 0;      // 进入当前状态的时刻
static uint32_t  gLastProbeMs = 0;      // 上次发起探针的时刻
static uint32_t  gProbeSentMs = 0;      // 非 0 = 有探针在等回显
static uint32_t  gLastRespMs  = 0;      // 最近一次收到盒子字节的时
static uint8_t   gProbeFails  = 0;
static uint8_t   gBootFails   = 0;
static bool      gSawBootDone = false;  // 看到 "boot complete"
static uint8_t   gProbeHits   = 0;      // 本窗口内 PROBE_TOKEN 出现的行数
static uint32_t  gPowerOffAt  = 0;      // 非 0 = 正在断电，到点恢复
static bool      gManualOff   = false;  // 人工强制断电（/power?on=0）
static uint32_t  gWdCycleCnt  = 0;      // 累计自动断电次数

WebServer server(80);

// ---------------------------- 环形缓冲 ----------------------------

static inline uint64_t availStart() {
  return (gTotal > (uint64_t)gCap) ? (gTotal - (uint64_t)gCap) : 0;
}

static void ringPut(uint8_t b, uint32_t nowMs, bool fromBox) {
  if (!gCap) return;
  if ((gTotal % TS_STEP) == 0) {
    uint64_t idx = gTotal / TS_STEP;
    if (idx < gStampCap) { gStamp[idx] = nowMs; if (idx + 1 > gStampCount) gStampCount = idx + 1; }
  }
  gRing[(size_t)(gTotal % (uint64_t)gCap)] = b;
  gTotal++;
  if (b == '\n') gLines++;
  if (fromBox) {
    gLastBoxMs = nowMs;
    gLastRespMs = nowMs;
    gSecBytes++;
    if (b == '\n') {
      gLine[gLineLen] = 0;
      // 探针标记计数：正常 shell 会回显 "echo S1WDOK" 再输出 "S1WDOK"，共 2 行
      if (gProbeSentMs && strstr(gLine, PROBE_TOKEN)) gProbeHits++;
      gLineReady = true;
      gLineLen = 0;
    }
    else if (gLineLen < sizeof(gLine) - 1) gLine[gLineLen++] = (char)b;
  }
}

static size_t readAt(uint64_t abs, uint8_t* out, size_t n) {
  if (!gCap || !n) return 0;
  uint64_t s = availStart();
  if (abs < s) {
    uint64_t skip = s - abs;
    if (skip >= (uint64_t)n) return 0;
    out += (size_t)skip; n -= (size_t)skip; abs = s;
  }
  if (abs >= gTotal) return 0;
  if (abs + (uint64_t)n > gTotal) n = (size_t)(gTotal - abs);
  size_t idx = (size_t)(abs % (uint64_t)gCap);
  size_t first = n;
  if (first > gCap - idx) first = gCap - idx;
  memcpy(out, gRing + idx, first);
  if (n > first) memcpy(out + first, gRing, n - first);
  return n;
}

static uint32_t stampAt(uint64_t abs) {
  uint64_t idx = abs / TS_STEP;
  if (gStamp && idx < gStampCount) return gStamp[idx % gStampCap];
  return millis();
}

static void writeStr(const char* s, uint32_t nowMs) {
  while (*s) ringPut((uint8_t)*s++, nowMs, false);
}

// ---------------------------- 启动标记 ----------------------------

static void markBoot(const char* label, uint32_t nowMs) {
  if (gLastBootMs && (nowMs - gLastBootMs) < 3000) return;   // 防抖；初值 0 表示还没记过
  gLastBootMs = nowMs;

  int slot;
  if (gBootN < MAX_BOOTS) {
    slot = gBootN;
    gBootN++;
  } else {
    slot = gBootHead;                             // 满了就覆盖最旧的一条
    gBootHead = (gBootHead + 1) % MAX_BOOTS;
  }
  gBoots[slot].abs = gTotal;
  gBoots[slot].ms  = nowMs;
  strncpy(gBoots[slot].label, label, sizeof(gBoots[slot].label) - 1);
  gBoots[slot].label[sizeof(gBoots[slot].label) - 1] = 0;
}

static void checkBootMarkers() {
  if (!gLineReady) return;
  gLineReady = false;
  uint32_t now = millis();
  if (strstr(gLine, "U-Boot 20") || strstr(gLine, "U-Boot 201"))  markBoot("u-boot", now);
  else if (strstr(gLine, "Linux version"))                        markBoot("kernel", now);
  else if (strstr(gLine, "Starting kernel"))                      markBoot("kexec/kernel", now);

  // init 跑到底会打 "s1-init: boot complete, handing console to shell"，
  // 之后 console 交给 /bin/sh -i，探针才有意义。这是"启动成功"的唯一硬证据。
  if (strstr(gLine, "boot complete")) gSawBootDone = true;
}

// ---------------------------- 落盘快照 ----------------------------

static void snapshotToFlash(const char* why) {
#if SNAPSHOT_ENABLE
  if (!gCap) return;
  uint64_t s = availStart();
  size_t n = (size_t)(gTotal - s);
  if (n > SNAPSHOT_BYTES) { s = gTotal - SNAPSHOT_BYTES; n = SNAPSHOT_BYTES; }
  File f = LittleFS.open("/last.log", "w");
  if (!f) return;
  f.printf("# snapshot '%s' esp_ms=%lu total=%llu\n", why, (unsigned long)millis(),
           (unsigned long long)gTotal);
  uint8_t buf[512];
  while (n) {
    size_t c = (n > sizeof(buf)) ? sizeof(buf) : n;
    size_t got = readAt(s, buf, c);
    if (!got) break;
    f.write(buf, got);
    s += got; n -= got;
  }
  f.close();
  gLastSnapTotal = gTotal;
#else
  (void)why;
#endif
}

// ---------------------------- 串口泵 ----------------------------

static void pumpUart() {
  while (Serial1.available() > 0) {
    int c = Serial1.read();
    if (c < 0) break;
    uint8_t b = (uint8_t)c;
    uint32_t now = millis();

    // 静默被打断
    if (gSilent) {
      uint32_t d = now - gSilenceMs;
      char m[96];
      snprintf(m, sizeof(m), "\n##### UART resumed after %lu s #####\n", (unsigned long)(d / 1000UL));
      writeStr(m, now);
      gSilent = false;
      snapshotToFlash("resume");
    }

    ringPut(b, now, true);
    if (b == '\n') checkBootMarkers();

#if MIRROR_USB
    if (Serial) Serial.write(b);
#endif
  }
}

// ---------------------------- 定时事务 ----------------------------

static void housekeeping() {
  uint32_t now = millis();

  // 速率统计
  if (now - gRateTickMs >= 1000) {
    gRateTickMs = now;
    gRate[gRateIdx] = (gSecBytes > 65535) ? 65535 : (uint16_t)gSecBytes;
    gRateIdx = (gRateIdx + 1) % 60;
    gSecBytes = 0;
  }

  // 静默判定
  if (!gSilent && gLastBoxMs && (now - gLastBoxMs > SILENCE_MS)) {
    gSilent = true;
    gSilenceMs = now;
    char m[112];
    snprintf(m, sizeof(m), "\n##### UART silent for %lu s (last byte total=%llu) #####\n",
             (unsigned long)(SILENCE_MS / 1000UL), (unsigned long long)gTotal);
    writeStr(m, now);
    snapshotToFlash("silence");
  }

  // 定期落盘：只在有新内容时写，写一次至少隔 10 分钟
#if SNAPSHOT_ENABLE
  static uint32_t lastPeriodic = 0;
  if (gTotal > gLastSnapTotal + 4096 && (now - lastPeriodic) >= SNAPSHOT_PERIOD_MS) {
    lastPeriodic = now;
    snapshotToFlash("periodic");
  }
#endif
}

// ---------------------------- 带外看门狗 ----------------------------

static inline void relayEngage(bool engage) {
#if RELAY_ACTIVE_HIGH
  digitalWrite(RELAY_PIN, engage ? HIGH : LOW);
#else
  digitalWrite(RELAY_PIN, engage ? LOW : HIGH);
#endif
}

static inline bool relayIsEngaged() {
#if RELAY_ACTIVE_HIGH
  return digitalRead(RELAY_PIN) == HIGH;
#else
  return digitalRead(RELAY_PIN) == LOW;
#endif
}

// 触点接的是 NC：不吸合 = 通电。所以"要盒子有电"就是"不吸合"
static void setBoxPower(bool on) { relayEngage(!on); }
static bool boxPowered()         { return !relayIsEngaged(); }

static void enterBootWait() {
  gWd          = WD_BOOTWAIT;
  gWdSince     = millis();
  gSawBootDone = false;
  gProbeSentMs = 0;
  gProbeHits   = 0;
  gProbeFails  = 0;
  gLastProbeMs = 0;
  gLastRespMs  = millis();
}

static void startPowerCycle(const char* why) {
  if (gPowerOffAt || gManualOff) return;
  gWdCycleCnt++;
  char m[160];
  snprintf(m, sizeof(m),
           "\n##### WATCHDOG: %s -> power off %lu s (cycle #%lu) #####\n",
           why, (unsigned long)(POWER_OFF_MS / 1000UL), (unsigned long)gWdCycleCnt);
  writeStr(m, millis());
  Serial.printf("[wd] cycle #%lu: %s\n", (unsigned long)gWdCycleCnt, why);
  setBoxPower(false);
  gPowerOffAt = millis() + POWER_OFF_MS;
  gProbeSentMs = 0;
  gProbeHits = 0;
  snapshotToFlash("wd-cycle");     // 断电前把现场落盘，掉电也不丢
}

static void sendProbe() {
#if !PROBE_ENABLE
  return;
#endif
  Serial1.print("\r");             // 先把可能残留的半行敲完，让提示符出来
  delay(80);
  Serial1.print("echo " PROBE_TOKEN "\r");
  gProbeSentMs = millis() ? millis() : 1;
  gProbeHits   = 0;
  Serial.println("[wd] probe sent");
}

// 判据说明：正常启动完成后 init 把 console 交给 /bin/sh -i，发下去的命令会被
// 回显一遍再执行一遍，所以 "S1WDOK" 必然出现至少两次。只出现一次说明 tty 还活着、
// 但没有进程在读（典型就是 init 卡在某个写操作上），这种情况一律按失败处理。
static void wdTick() {
  // RELAY_ENABLE=0（当前）：ESP32 纯被动监听，不做任何探测、不动盒子供电。
  // 状态机整体短路，/wd 只显示 "disabled"。
#if !RELAY_ENABLE
  return;
#endif

  uint32_t now = millis();

  if (gManualOff) {                       // 人工强制断电，不自动恢复
    if (boxPowered()) setBoxPower(false);
    return;
  }

  if (gPowerOffAt) {                      // 正在断电
    if ((int32_t)(now - gPowerOffAt) >= 0) {
      gPowerOffAt = 0;
      setBoxPower(true);
      Serial.println("[wd] power restored");
      enterBootWait();
    }
    return;
  }

  if (gWd == WD_GIVENUP) return;

  // ---------- 等启动完成 ----------
  if (gWd == WD_BOOTWAIT) {
    if (gSawBootDone) {
      gWd = WD_HEALTHY; gWdSince = now;
      gBootFails = 0; gProbeFails = 0; gProbeSentMs = 0; gLastProbeMs = now;
      Serial.println("[wd] healthy (boot complete)");
      return;
    }
    // ESP 可能比盒子晚通电很久，先在窗口内探一次 shell，探通就直接进健康态
    if (!gProbeSentMs && (int32_t)(now - gWdSince) >= (int32_t)BOOT_PROBE_AT_MS) sendProbe();
    if (gProbeSentMs) {
      if (gProbeHits >= 2) {
        gProbeSentMs = 0;
        gWd = WD_HEALTHY; gWdSince = now;
        gBootFails = 0; gProbeFails = 0; gLastProbeMs = now;
        Serial.println("[wd] healthy (probe answered)");
        return;
      }
      if ((int32_t)(now - gProbeSentMs) >= (int32_t)PROBE_TIMEOUT_MS) gProbeSentMs = 0;
    }
    if ((int32_t)(now - gWdSince) >= (int32_t)BOOT_WAIT_MS) {
      gBootFails++;
      Serial.printf("[wd] boot timeout, fails=%u/%u\n", gBootFails, BOOT_FAIL_MAX);
      if (gBootFails >= BOOT_FAIL_MAX) {
        gWd = WD_GIVENUP;
        writeStr("\n##### WATCHDOG: gave up after 3 failed boots #####\n", now);
        Serial.println("[wd] GIVEN UP");
        snapshotToFlash("wd-giveup");
      } else {
        startPowerCycle("boot timeout");
      }
    }
    return;
  }

  // ---------- 健康模式：定时探针 ----------
  if (gProbeSentMs) {
    if (gProbeHits >= 2) {
      gProbeSentMs = 0;
      gProbeFails = 0;
      Serial.println("[wd] probe ok");
    } else if ((int32_t)(now - gProbeSentMs) >= (int32_t)PROBE_TIMEOUT_MS) {
      gProbeSentMs = 0;
      gProbeFails++;
      Serial.printf("[wd] probe timeout, fails=%u/%u\n", gProbeFails, PROBE_FAIL_MAX);
      if (gProbeFails >= PROBE_FAIL_MAX) {
        gProbeFails = 0;
        startPowerCycle("probe timeout x4");
      }
    }
    return;
  }

  if ((int32_t)(now - gLastProbeMs) >= (int32_t)PROBE_PERIOD_MS) {
    gLastProbeMs = now;
    sendProbe();
  }
}

static uint32_t rateBps() {
  uint32_t sum = 0;
  for (int i = 0; i < 60; i++) sum += gRate[i];
  return sum / 60;
}

// ---------------------------- 末尾定位 ----------------------------

static uint64_t findTailStart(size_t maxLines, size_t maxBytes) {
  uint64_t s = availStart();
  uint64_t pos = gTotal;
  if (pos <= s || !maxLines) return pos;
  uint8_t buf[256];
  size_t lines = 0;
  while (pos > s && lines <= maxLines && (size_t)(gTotal - pos) < maxBytes) {
    size_t chunk = sizeof(buf);
    if ((size_t)(pos - s) < chunk) chunk = (size_t)(pos - s);
    uint64_t st = pos - chunk;
    size_t got = readAt(st, buf, chunk);
    if (!got) break;
    for (size_t i = got; i > 0; i--) {
      if (buf[i - 1] == '\n') {
        lines++;
        if (lines > maxLines) return st + i;
      }
    }
    pos = st;
  }
  return pos;
}

// ---------------------------- HTTP ----------------------------

static const char PAGE_HTML[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>S1 Sniffer</title><style>
body{background:#111;color:#ddd;font:13px/1.45 ui-monospace,Menlo,Consolas,monospace;margin:0;padding:12px}
#h{position:sticky;top:0;background:#111;border-bottom:1px solid #333;padding-bottom:8px;margin-bottom:8px}
#s{color:#7fd;white-space:pre-wrap}
pre{white-space:pre-wrap;word-break:break-all;margin:0}
a,button{color:#8cf;background:#1b1b1b;border:1px solid #333;border-radius:4px;padding:2px 8px;text-decoration:none;font:inherit;cursor:pointer}
.bad{color:#f77}
</style></head><body>
<div id="h"><div id="s">loading…</div>
<div style="margin-top:6px"><a href="/raw?dl=1">下载全部</a>
<a href="/boots" target="_blank">启动记录</a>
<a href="/wd" target="_blank">状态</a>
<button onclick="fetch('/clear').then(()=>location.reload())">清空</button></div></div>
<pre id="log"></pre>
<script>
let last=0;
async function tick(){
  try{
    const st=await (await fetch('/status')).json();
    let w={};
    try{ w=await (await fetch('/wd')).json(); }catch(e){}
    document.getElementById('s').innerHTML=
      'uptime '+st.uptime_s+'s  bytes '+st.total+'  lines '+st.lines+
      '  rate '+st.rate_bps+'B/s  last '+st.last_age_ms+'ms ago'+
      (st.silent?'  <span class="bad">SILENT</span>':'')+
      '\nreset '+st.reset+'  heap '+st.heap+'  psram '+st.psram+'  sta '+st.clients+
      '  boots '+st.boots+'  ip '+st.ip+
      '\nwd '+(w.state||'?')+'  power '+(w.powered?'ON':'<span class="bad">OFF</span>')+
      '  cycles '+(w.cycles??'-')+'  bfail '+(w.boot_fails??'-')+'  pfail '+(w.probe_fails??'-')+
      (w.manual_off?'  <span class="bad">MANUAL OFF</span>':'');
    const r=await fetch('/tail?n=260');
    document.getElementById('log').textContent=await r.text();
  }catch(e){}
}
tick();setInterval(tick,1500);
</script></body></html>)HTML";

static void handleRoot() {
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "text/html; charset=utf-8", PAGE_HTML);
}

static void handleStatus() {
  String j = "{";
  j += "\"uptime_s\":" + String(millis() / 1000UL);
  j += ",\"total\":" + String((unsigned long long)gTotal);
  j += ",\"window\":" + String((unsigned long long)gCap);
  j += ",\"start\":" + String((unsigned long long)availStart());
  j += ",\"lines\":" + String((unsigned long long)gLines);
  j += ",\"rate_bps\":" + String(rateBps());
  j += ",\"last_age_ms\":" + String(gLastBoxMs ? (millis() - gLastBoxMs) : 0);
  j += ",\"silent\":";
  j += gSilent ? "true" : "false";
  j += ",\"boots\":" + String(gBootN);
  j += ",\"clients\":" + String(WiFi.softAPgetStationNum());
  j += ",\"heap\":" + String(esp_get_free_heap_size());
  j += ",\"psram\":" + String(ESP.getFreePsram());
  j += ",\"ip\":\"" + WiFi.softAPIP().toString() + "\"";
  j += ",\"reset\":\"";
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  j += "poweron";  break;
    case ESP_RST_EXT:      j += "ext";      break;
    case ESP_RST_SW:       j += "sw";       break;
    case ESP_RST_PANIC:    j += "panic";    break;
    case ESP_RST_INT_WDT:  j += "int_wdt";  break;
    case ESP_RST_TASK_WDT: j += "task_wdt"; break;
    case ESP_RST_WDT:      j += "wdt";      break;
    case ESP_RST_BROWNOUT: j += "brownout"; break;
    case ESP_RST_DEEPSLEEP:j += "deepsleep";break;
    default:               j += "unknown";  break;
  }
  j += "\"}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

static void handleTail() {
  size_t n = 200;
  if (server.hasArg("n")) {
    long v = server.arg("n").toInt();
    if (v > 0) n = (size_t)v;
  }
  uint64_t start = findTailStart(n, 256u * 1024u);
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/plain; charset=utf-8", "");
  uint8_t buf[1024];
  uint64_t pos = start;
  while (pos < gTotal) {
    size_t want = (gTotal - pos > sizeof(buf)) ? sizeof(buf) : (size_t)(gTotal - pos);
    size_t got = readAt(pos, buf, want);
    if (!got) break;
    server.sendContent((const char*)buf, got);
    pos += got;
  }
  server.sendContent("");
}

static void handleRaw() {
  uint64_t from = availStart();
  if (server.hasArg("from")) from = strtoull(server.arg("from").c_str(), nullptr, 10);
  bool dl = server.hasArg("dl");
  if (dl) server.sendHeader("Content-Disposition", "attachment; filename=s1-uart.log");
  server.sendHeader("X-From", String((unsigned long long)from));
  server.sendHeader("X-Total", String((unsigned long long)gTotal));
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/plain; charset=utf-8", "");
  uint8_t buf[1024];
  uint64_t pos = from;
  while (pos < gTotal) {
    size_t want = (gTotal - pos > sizeof(buf)) ? sizeof(buf) : (size_t)(gTotal - pos);
    size_t got = readAt(pos, buf, want);
    if (!got) break;
    server.sendContent((const char*)buf, got);
    pos += got;
  }
  server.sendContent("");
}

static void handleBoots() {
  String j = "[";
  for (int i = 0; i < gBootN; i++) {
    int slot = (gBootHead + i) % MAX_BOOTS;
    if (i) j += ",";
    j += "{\"i\":" + String(i);
    j += ",\"abs\":" + String((unsigned long long)gBoots[slot].abs);
    j += ",\"ms\":" + String((unsigned long)gBoots[slot].ms);
    j += ",\"label\":\"" + String(gBoots[slot].label) + "\"}";
  }
  j += "]";
  server.send(200, "application/json", j);
}

static void handleBoot() {
  int id = server.hasArg("id") ? server.arg("id").toInt() : 0;
  size_t nb = 65536;
  if (server.hasArg("bytes")) {
    long v = server.arg("bytes").toInt();
    if (v > 0) nb = (size_t)v;
  }
  if (id < 0 || id >= gBootN) { server.send(404, "text/plain", "no such boot"); return; }
  int slot = (gBootHead + id) % MAX_BOOTS;
  uint64_t from = gBoots[slot].abs;
  if (from > gTotal) from = gTotal;
  uint64_t to = from + nb;
  if (to > gTotal) to = gTotal;

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/plain; charset=utf-8", "");
  uint8_t buf[1024];
  uint64_t pos = from;
  while (pos < to) {
    size_t want = (to - pos > sizeof(buf)) ? sizeof(buf) : (size_t)(to - pos);
    size_t got = readAt(pos, buf, want);
    if (!got) break;
    server.sendContent((const char*)buf, got);
    pos += got;
  }
  server.sendContent("");
}

static void handleClear() {
  gTotal = 0; gLines = 0; gStampCount = 0; gLineLen = 0;
  gSilent = false; gLastBoxMs = millis();
  memset(gBoots, 0, sizeof(gBoots));
  gBootN = 0; gBootHead = 0; gLastBootMs = 0;
  server.send(200, "text/plain", "cleared");
}

static void handleTx() {
#if ALLOW_TX
  if (!server.hasArg("c")) { server.send(400, "text/plain", "need c"); return; }
  String c = server.arg("c");
  Serial1.print(c);
  server.send(200, "text/plain", "sent " + String(c.length()) + " bytes");
#else
  server.send(403, "text/plain", "ALLOW_TX is 0");
#endif
}

static const char* wdStateName() {
#if !RELAY_ENABLE
  return "disabled";
#else
  switch (gWd) {
    case WD_BOOTWAIT: return "bootwait";
    case WD_HEALTHY:  return "healthy";
    case WD_GIVENUP:  return "givenup";
  }
  return "unknown";
#endif
}

static void handleWd() {
  String j = "{";
  j += "\"relay_enable\":";
  j += RELAY_ENABLE ? "true" : "false";
  j += ",\"probe_enable\":";
  j += PROBE_ENABLE ? "true" : "false";
  j += ",\"state\":\"" + String(wdStateName()) + "\"";
  j += ",\"relay_pin\":" + String(RELAY_PIN);
  j += ",\"powered\":";
  j += boxPowered() ? "true" : "false";
  j += ",\"manual_off\":";
  j += gManualOff ? "true" : "false";
  j += ",\"cycles\":" + String(gWdCycleCnt);
  j += ",\"boot_fails\":" + String(gBootFails);
  j += ",\"probe_fails\":" + String(gProbeFails);
  j += ",\"probe_hits\":" + String(gProbeHits);
  j += ",\"probe_pending\":";
  j += gProbeSentMs ? "true" : "false";
  j += ",\"state_age_ms\":" + String((unsigned long)(millis() - gWdSince));
  j += ",\"last_resp_age_ms\":" + String(gLastRespMs ? (unsigned long)(millis() - gLastRespMs) : 0);
  j += ",\"boot_complete_seen\":";
  j += gSawBootDone ? "true" : "false";
  j += "}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

static void handlePower() {
#if !RELAY_ENABLE
  server.send(503, "text/plain", "relay disabled (RELAY_ENABLE=0), nothing to switch");
  return;
#else
  if (!server.hasArg("on")) {
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "text/plain", boxPowered() ? "on" : "off");
    return;
  }
  bool on = (server.arg("on") != "0");
  gManualOff  = !on;
  gPowerOffAt = 0;
  setBoxPower(on);
  gProbeSentMs = 0;
  gProbeHits = 0;
  if (on) enterBootWait();
  server.send(200, "text/plain", on ? "power on" : "power off (manual hold)");
#endif
}

static void handleCycle() {
#if !RELAY_ENABLE
  server.send(503, "text/plain", "relay disabled (RELAY_ENABLE=0), nothing to cycle");
  return;
#else
  unsigned long secs = POWER_OFF_MS / 1000UL;
  if (server.hasArg("s")) {
    long v = server.arg("s").toInt();
    if (v > 0 && v <= 120) secs = (unsigned long)v;
  }
  gManualOff  = false;
  setBoxPower(false);
  gPowerOffAt = millis() + secs * 1000UL;
  gProbeSentMs = 0;
  gProbeHits = 0;
  gWdCycleCnt++;
  char m[128];
  snprintf(m, sizeof(m), "\n##### MANUAL: /cycle off %lu s #####\n", secs);
  writeStr(m, millis());
  snapshotToFlash("manual-cycle");
  server.send(200, "text/plain", "cycling " + String(secs) + "s");
#endif
}

static void handleNotFound() { server.send(404, "text/plain", "404"); }

// ---------------------------- 云端回传 (MQTT) ----------------------------
// ESP32 以 STA 身份加入宿舍 WiFi（"Genshin Impact"，光猫全天供电），
// 联网后连 VPS 的 mosquitto(1883)：把盒子串口日志推到 s1/esp32/log（VPS 上由
// s1esp-log.service 落 /var/log/s1/esp32.log），并订阅 s1/esp32/cmd ——
// VPS 上执行 `s1esp '命令'` 发来的负载直接写进盒子串口。手写最小 MQTT 3.1.1 (QoS0)。
#if CLOUD_ENABLE
static WiFiClient gMq;
static bool     gMqUp          = false;
static uint32_t gMqLastTry     = 0;
static uint32_t gMqLastPing    = 0;
static uint32_t gMqBackoff     = 5000;
static uint32_t gWifiLastTry   = 0;
static uint32_t gCloudLastMeta = 0;
static uint64_t gCloudSent     = 0;        // 已回传到云端的绝对偏移
static char     gStaIp[20]     = "-";
static int      gStaRssi       = 0;
static uint32_t gMqCmdCnt      = 0;        // 收到多少条远程串口命令（调试/自测用）
static uint8_t  gMqTx[CLOUD_LOG_CHUNK];
static uint8_t  gMqRx[1024];

static size_t mqVarint(uint8_t* p, size_t len) {
  size_t i = 0;
  do { uint8_t b = (uint8_t)(len % 128); len /= 128; if (len) b |= 0x80; p[i++] = b; } while (len);
  return i;
}

static bool mqReadByte(uint8_t& out, uint32_t toMs) {
  uint32_t t0 = millis();
  while (millis() - t0 <= toMs) {
    if (gMq.available() > 0) {
      int c = gMq.read();
      if (c >= 0) { out = (uint8_t)c; return true; }
    } else if (!gMq.connected()) {
      return false;
    }
    delay(1);
  }
  return false;
}

static bool mqReadExact(uint8_t* buf, size_t n, uint32_t toMs) {
  uint32_t t0 = millis();
  size_t got = 0;
  while (got < n && (millis() - t0) <= toMs) {
    if (gMq.available() > 0) {
      int c = gMq.read();
      if (c >= 0) buf[got++] = (uint8_t)c;
    } else if (!gMq.connected()) {
      return false;
    } else {
      delay(1);
    }
  }
  return got == n;
}

static bool mqSendPublish(const char* topic, const uint8_t* data, size_t len) {
  size_t tl = strlen(topic);
  size_t rem = 2 + tl + len;
  uint8_t hdr[6];
  hdr[0] = 0x30;                            // PUBLISH, QoS0
  size_t hi = 1 + mqVarint(hdr + 1, rem);
  uint8_t tb[2] = { (uint8_t)(tl >> 8), (uint8_t)(tl & 0xff) };
  size_t w = gMq.write(hdr, hi);
  w += gMq.write(tb, 2);
  w += gMq.write((const uint8_t*)topic, tl);
  if (len) w += gMq.write(data, len);
  return w == hi + rem;
}

static bool mqSubscribe(const char* topic) {
  size_t tl = strlen(topic);
  size_t rem = 2 + 2 + tl + 1;
  if (2 + 2 + tl + 1 > 64) return false;
  uint8_t hdr[6];
  hdr[0] = 0x82;                            // SUBSCRIBE
  size_t hi = 1 + mqVarint(hdr + 1, rem);
  uint8_t body[64];
  body[0] = 0x00; body[1] = 0x01;           // packet id 1
  body[2] = (uint8_t)(tl >> 8); body[3] = (uint8_t)(tl & 0xff);
  memcpy(body + 4, topic, tl);
  body[4 + tl] = 0x00;                      // requested QoS 0
  size_t w = gMq.write(hdr, hi);
  w += gMq.write(body, 2 + 2 + tl + 1);
  return w == hi + rem;
}

static bool mqConnect() {
  gMq.stop();
  if (!gMq.connect(MQTT_HOST, MQTT_PORT, 3000)) return false;
  gMq.setNoDelay(true);

  char cid[32];
  uint64_t mac = ESP.getEfuseMac();
  snprintf(cid, sizeof(cid), "s1esp-%04x%04x", (unsigned)(mac >> 32), (unsigned)mac);
  size_t cl = strlen(cid), ul = strlen(MQTT_USER), pl = strlen(MQTT_PASS);
  if (ul > 60 || pl > 60) { gMq.stop(); return false; }
  size_t rem = 10 + (2 + cl) + (2 + ul) + (2 + pl);
  uint8_t hdr[6];
  hdr[0] = 0x10;                            // CONNECT
  size_t hi = 1 + mqVarint(hdr + 1, rem);
  uint8_t vh[10] = { 0x00, 0x04, 'M', 'Q', 'T', 'T', 0x04,
                     0xC2,                   // username + password + clean session
                     (uint8_t)(MQTT_KEEPALIVE_S >> 8), (uint8_t)(MQTT_KEEPALIVE_S & 0xff) };
  size_t w = gMq.write(hdr, hi);
  w += gMq.write(vh, 10);
  uint8_t lb[2];
  lb[0] = 0; lb[1] = (uint8_t)cl; w += gMq.write(lb, 2); w += gMq.write((const uint8_t*)cid, cl);
  lb[0] = 0; lb[1] = (uint8_t)ul; w += gMq.write(lb, 2); w += gMq.write((const uint8_t*)MQTT_USER, ul);
  lb[0] = 0; lb[1] = (uint8_t)pl; w += gMq.write(lb, 2); w += gMq.write((const uint8_t*)MQTT_PASS, pl);
  if (w != hi + rem) { gMq.stop(); return false; }

  uint8_t ack[4];
  if (!mqReadExact(ack, 4, 2000)) { gMq.stop(); return false; }
  if (ack[0] != 0x20 || ack[3] != 0x00) { gMq.stop(); return false; }
  return true;
}

static void mqPoll() {
  while (gMq.available() > 0) {
    uint8_t b;
    if (!mqReadByte(b, 300)) return;
    uint8_t type = b & 0xF0;
    size_t rem = 0, mul = 1;
    while (true) {
      if (!mqReadByte(b, 300)) { gMq.stop(); gMqUp = false; return; }
      rem += (size_t)(b & 0x7F) * mul;
      if (!(b & 0x80)) break;
      mul *= 128;
      if (mul > 2097152UL || rem > 65535UL) { gMq.stop(); gMqUp = false; return; }
    }
    if (rem > sizeof(gMqRx)) { gMq.stop(); gMqUp = false; return; }
    if (rem && !mqReadExact(gMqRx, rem, 1000)) { gMq.stop(); gMqUp = false; return; }
    if (type == 0x30 && rem >= 2) {         // PUBLISH QoS0
      size_t tl = ((size_t)gMqRx[0] << 8) | gMqRx[1];
      size_t cl = strlen(MQTT_TOPIC_CMD);
      if (tl + 2 <= rem && tl == cl && memcmp(gMqRx + 2, MQTT_TOPIC_CMD, tl) == 0) {
        size_t off = 2 + tl, plen = rem - off;
        if (plen) {
          Serial1.write(gMqRx + off, plen);
          if (gMqRx[rem - 1] != '\n') Serial1.write('\n');
          gMqCmdCnt++;
          Serial.printf("[cloud] cmd->uart %u bytes\n", (unsigned)plen);
        }
      }
    }
  }
  if (!gMq.connected()) { gMq.stop(); gMqUp = false; }
}

static void cloudPumpLogs() {
  if (!gMqUp) return;
  uint64_t s = availStart();
  if (gCloudSent < s) gCloudSent = s;       // 环缓冲已覆盖掉的老数据只能跳过
  if (gCloudSent >= gTotal) return;
  int budget = 4;                           // 每次 loop 最多发 4 块，别饿死 HTTP 服务
  while (budget-- > 0 && gCloudSent < gTotal) {
    size_t avail = (size_t)(gTotal - gCloudSent);
    size_t want = avail > CLOUD_LOG_CHUNK ? CLOUD_LOG_CHUNK : avail;
    size_t got = readAt(gCloudSent, gMqTx, want);
    if (!got) return;
    size_t sendLen = got;
    if (avail > want) {                     // 还有后文：尽量截在完整行尾
      while (sendLen > 0 && gMqTx[sendLen - 1] != '\n') sendLen--;
      if (sendLen == 0) sendLen = got;      // 单行超长就硬发
    }
    if (!mqSendPublish(MQTT_TOPIC_LOG, gMqTx, sendLen)) { gMq.stop(); gMqUp = false; return; }
    gCloudSent += sendLen;
  }
}

static void cloudTick() {
  uint32_t now = millis();
  if (!strlen(STA_SSID)) return;

  if (WiFi.status() != WL_CONNECTED) {
    if (gMqUp) { gMq.stop(); gMqUp = false; }
    if (now - gWifiLastTry >= CLOUD_WIFI_RETRY_MS || gWifiLastTry == 0) {
      gWifiLastTry = now;
      WiFi.begin(STA_SSID, STA_PASS);
      Serial.println("[cloud] wifi begin/reconnect");
    }
    return;
  }

  IPAddress ip = WiFi.localIP();
  snprintf(gStaIp, sizeof(gStaIp), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
  gStaRssi = WiFi.RSSI();

  if (!gMqUp) {
    if (now - gMqLastTry < gMqBackoff) return;
    gMqLastTry = now;
    Serial.printf("[cloud] mqtt connect %s:%d ...\n", MQTT_HOST, MQTT_PORT);
    if (!mqConnect()) {
      if (gMqBackoff < 30000UL) gMqBackoff *= 2;
      Serial.printf("[cloud] mqtt connect fail (backoff %lu ms)\n", (unsigned long)gMqBackoff);
      return;
    }
    gMqUp = true;
    gMqBackoff = 5000;
    gMqLastPing = now;
    gCloudLastMeta = now;
    mqSubscribe(MQTT_TOPIC_CMD);
    char m[160];
    snprintf(m, sizeof(m), "\n### ESP32 uplink online ip=%s rssi=%d total=%llu ###\n",
             gStaIp, gStaRssi, (unsigned long long)gTotal);
    mqSendPublish(MQTT_TOPIC_LOG, (const uint8_t*)m, strlen(m));
    Serial.printf("[cloud] mqtt online ip=%s\n", gStaIp);
    return;
  }

  mqPoll();
  if (!gMqUp) return;

  if (now - gMqLastPing >= 25000UL) {       // keepalive=60s，25s 发一次 PINGREQ
    gMqLastPing = now;
    uint8_t p[2] = { 0xC0, 0x00 };
    gMq.write(p, 2);
  }

  cloudPumpLogs();
  if (!gMqUp) return;

  if (now - gCloudLastMeta >= 300000UL) {
    gCloudLastMeta = now;
    char m[160];
    snprintf(m, sizeof(m), "\n[esp] up=%lus ip=%s rssi=%d total=%llu sent=%llu\n",
             (unsigned long)(now / 1000UL), gStaIp, gStaRssi,
             (unsigned long long)gTotal, (unsigned long long)gCloudSent);
    mqSendPublish(MQTT_TOPIC_LOG, (const uint8_t*)m, strlen(m));
  }
}
#endif

static void handleCloud() {
  String j = "{";
  j += "\"enable\":"; j += CLOUD_ENABLE ? "true" : "false";
  j += ",\"wifi_configured\":"; j += strlen(STA_SSID) ? "true" : "false";
  j += ",\"wifi_connected\":"; j += (WiFi.status() == WL_CONNECTED) ? "true" : "false";
#if CLOUD_ENABLE
  j += ",\"sta_ip\":\"" + String(gStaIp) + "\"";
  j += ",\"rssi\":" + String(gStaRssi);
  j += ",\"mqtt\":"; j += gMqUp ? "true" : "false";
  j += ",\"sent\":" + String((unsigned long long)gCloudSent);
  j += ",\"total\":" + String((unsigned long long)gTotal);
  j += ",\"cmds\":" + String(gMqCmdCnt);
#else
  j += ",\"sta_ip\":\"-\",\"rssi\":0,\"mqtt\":false,\"sent\":0,\"total\":0,\"cmds\":0";
#endif
  j += "}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

// ---------------------------- 初始化 ----------------------------

static void setupWifi() {
  WiFi.persistent(false);
  WiFi.disconnect(true);              // 清掉可能残留的 STA 配置，避免模式冲突
  delay(50);

  if (strlen(STA_SSID)) {
    WiFi.mode(WIFI_AP_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(STA_SSID, STA_PASS);
  } else {
    WiFi.mode(WIFI_AP);
  }
  delay(100);
  Serial.printf("[wifi] mode=%d\n", (int)WiFi.getMode());

  WiFi.setTxPower(WIFI_TX_POWER);     // 必须在 mode 之后、softAP 之前
  delay(50);

  IPAddress ip, gw, mask;
  ip.fromString(AP_IP_STR);
  gw = ip;
  mask.fromString("255.255.255.0");
  WiFi.softAPConfig(ip, gw, mask);

  bool ok = strlen(AP_PASS)
      ? WiFi.softAP(AP_SSID, AP_PASS, AP_CHANNEL, 0, 4)
      : WiFi.softAP(AP_SSID, nullptr, AP_CHANNEL, 0, 4);
  delay(200);                         // 给射频一点时间把 beacon 发出去
  Serial.printf("[wifi] softAP=%d ssid=%s ch=%d ip=%s mac=%s stations=%d\n",
                (int)ok, AP_SSID, AP_CHANNEL,
                WiFi.softAPIP().toString().c_str(),
                WiFi.softAPmacAddress().c_str(),
                (int)WiFi.softAPgetStationNum());
  MDNS.begin("s1sniffer");
}

void setup() {
  // 继电器第一个初始化：上电默认"不吸合" = NC 闭合 = 盒子保持供电。
  // 这样 ESP 自身复位/崩在 boot 阶段也不会把盒子断电。
  // RELAY_ENABLE=0 时连 pinMode 都不做，GPIO4 保持高阻，绝不干预板上任何东西。
#if RELAY_ENABLE
  pinMode(RELAY_PIN, OUTPUT);
  relayEngage(false);
#endif

  Serial.begin(115200);
  delay(50);

  // 缓冲：优先 PSRAM；没有就退到内部堆（容量会小很多）
  size_t want = RING_BYTES;
  gRing = (uint8_t*)heap_caps_malloc(want, MALLOC_CAP_SPIRAM);
  if (!gRing) {
    want = 256u * 1024u;
    gRing = (uint8_t*)malloc(want);
  }
  gCap = gRing ? want : 0;
  if (gCap) {
    gStampCap = gCap / TS_STEP + 2;
    gStamp = (uint32_t*)heap_caps_malloc(gStampCap * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    if (!gStamp) gStamp = (uint32_t*)malloc(gStampCap * sizeof(uint32_t));
    if (!gStamp) gStampCap = 0;
    else memset(gStamp, 0, gStampCap * sizeof(uint32_t));
  }

#if SNAPSHOT_ENABLE
  bool fsok = LittleFS.begin(true);
  Serial.printf("[s1sniffer] littlefs=%d total=%u used=%u\n",
                (int)fsok, (unsigned)LittleFS.totalBytes(), (unsigned)LittleFS.usedBytes());
#endif

  Serial1.setRxBufferSize(8192);
  Serial1.begin(BOX_BAUD, SERIAL_8N1, UART_RX_PIN, UART_TX_PIN);

  setupWifi();

  server.on("/",       handleRoot);
  server.on("/status", handleStatus);
  server.on("/tail",   handleTail);
  server.on("/raw",    handleRaw);
  server.on("/boots",  handleBoots);
  server.on("/boot",   handleBoot);
  server.on("/clear",  handleClear);
  server.on("/tx",     handleTx);
  server.on("/wd",     handleWd);
  server.on("/power",  handlePower);
  server.on("/cycle",  handleCycle);
  server.on("/cloud",  handleCloud);
  server.onNotFound(handleNotFound);
  server.begin();

  gLastBoxMs   = millis();
  gRateTickMs  = millis();
  gLastRespMs  = millis();
  gWdSince     = millis();
  gWd          = WD_BOOTWAIT;
  gSawBootDone = false;

  Serial.printf("\n[s1sniffer] cap=%u bytes, ap=%s ip=%s ch=%d\n",
                (unsigned)gCap, AP_SSID, WiFi.softAPIP().toString().c_str(), AP_CHANNEL);
#if RELAY_ENABLE
  Serial.printf("[s1sniffer] relay gpio=%d engaged=%d box_power=%d\n",
                RELAY_PIN, (int)relayIsEngaged(), (int)boxPowered());
  Serial.println("[s1sniffer] wd: boot window 300s | probe 300s | 4 misses -> 5s cycle | 3 boot fails -> give up");
#else
  Serial.println("[s1sniffer] relay/watchdog: DISABLED - passive sniffer only, gpio4 untouched");
#endif
  Serial.println("[s1sniffer] endpoints: / /status /tail /raw /boots /boot /clear /tx /wd /cloud");
}

void loop() {
  pumpUart();
  housekeeping();
  wdTick();
  server.handleClient();
#if CLOUD_ENABLE
  cloudTick();
#endif
  delay(1);
}
