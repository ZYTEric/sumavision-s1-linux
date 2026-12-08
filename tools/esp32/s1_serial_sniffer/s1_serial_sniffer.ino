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
#include <WebServer.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <esp_system.h>
#include <esp_heap_caps.h>

// ============================ 用户配置 ============================

#define UART_RX_PIN     17          // 接盒子 TX
#define UART_TX_PIN     18          // 接盒子 RX（默认不用）
#define BOX_BAUD        115200

#define RING_BYTES      (2u * 1024u * 1024u)   // 环形缓冲，放 PSRAM
#define TS_STEP         128                    // 每 128 字节记一个时间戳

#define AP_SSID         "S1Sniffer"
#define AP_PASS         ""           // >=8 位；想开放就改成 ""
#define AP_CHANNEL      1                      // 避开盒子热点所在信道
#define AP_IP_STR       "192.168.44.1"         // 别用 192.168.4.1，那是盒子的

// 可选：让 ESP 同时加入盒子的开放热点（S1-Linux），这样在盒子正常时
// 从盒子网络也能看日志。盒子挂死时这条没用，主线还是自己的 AP。
#define STA_SSID        ""
#define STA_PASS        ""

#define WIFI_TX_POWER   WIFI_POWER_8_5dBm      // 供电吃紧就换 WIFI_POWER_2dBm

#define SILENCE_MS          60000UL            // 超过这么久没字节 -> 判定静默
#define MAX_BOOTS           8                  // 最多记几次启动
#define SNAPSHOT_ENABLE     1                  // 把现场落一份到 Flash
#define SNAPSHOT_PERIOD_MS  600000UL           // 10 分钟落一次
#define SNAPSHOT_BYTES      (32u * 1024u)      // 每次落最后 32KB
#define ALLOW_TX            1                  // 1 = 允许 /tx 往盒子敲命令
#define MIRROR_USB          1                  // 1 = 同时打到 USB 串口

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
    gSecBytes++;
    if (b == '\n') { gLine[gLineLen] = 0; gLineReady = true; gLineLen = 0; }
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
<button onclick="fetch('/clear').then(()=>location.reload())">清空</button></div></div>
<pre id="log"></pre>
<script>
let last=0;
async function tick(){
  try{
    const st=await (await fetch('/status')).json();
    document.getElementById('s').innerHTML=
      'uptime '+st.uptime_s+'s  bytes '+st.total+'  lines '+st.lines+
      '  rate '+st.rate_bps+'B/s  last '+st.last_age_ms+'ms ago'+
      (st.silent?'  <span class="bad">SILENT</span>':'')+
      '\nreset '+st.reset+'  heap '+st.heap+'  psram '+st.psram+'  sta '+st.clients+
      '  boots '+st.boots+'  ip '+st.ip;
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

static void handleNotFound() { server.send(404, "text/plain", "404"); }

// ---------------------------- 初始化 ----------------------------

static void setupWifi() {
  WiFi.persistent(false);
  if (strlen(STA_SSID)) {
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(STA_SSID, STA_PASS);
  } else {
    WiFi.mode(WIFI_AP);
  }

  IPAddress ip, gw, mask;
  ip.fromString(AP_IP_STR);
  gw = ip;
  mask.fromString("255.255.255.0");
  WiFi.softAPConfig(ip, gw, mask);

  if (strlen(AP_PASS)) WiFi.softAP(AP_SSID, AP_PASS, AP_CHANNEL, 0, 4);
  else                 WiFi.softAP(AP_SSID, nullptr, AP_CHANNEL, 0, 4);

  WiFi.setTxPower(WIFI_TX_POWER);     // 关键：压低发射功率，保护盒子的 3.3V
  MDNS.begin("s1sniffer");
}

void setup() {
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
  LittleFS.begin(true);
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
  server.onNotFound(handleNotFound);
  server.begin();

  gLastBoxMs = millis();
  gRateTickMs = millis();

  Serial.printf("\n[s1sniffer] cap=%u bytes, ap=%s ip=%s\n",
                (unsigned)gCap, AP_SSID, WiFi.softAPIP().toString().c_str());
}

void loop() {
  pumpUart();
  housekeeping();
  server.handleClient();
  delay(1);
}
