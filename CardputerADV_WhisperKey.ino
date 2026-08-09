/* =====================================================================
 *  Cardputer-ADV · 无线耳语听写键盘 (Whisper Voice Keyboard) v1.0
 * ---------------------------------------------------------------------
 *  硬件 : M5Stack Cardputer-ADV (Stamp-S3A / ESP32-S3FN8, 8MB Flash, 无PSRAM)
 *         ES8311 codec + 高信噪比 MEMS 麦克风 / ST7789V2 240x135
 *         TCA8418 键盘(INT=G11) / 电池 1750mAh, 电压 ADC=G10 / IMU BMI270
 *  环境 : Arduino - M5Stack 开发板包 >= 3.2.2, 选板 "M5Cardputer"
 *         库: M5Cardputer >= 1.1.0, M5Unified >= 0.2.8, M5GFX >= 0.2.10
 *         Flash Size = 8MB; Partition Scheme = 8M with spiffs (3MB APP/1.5MB SPIFFS)
 *  功能 : 按住 PTT -> 16kHz/16bit 无损 PCM 经 TCP 实时推给 PC ->
 *         PC 端 faster-whisper 转写 -> SendInput 敲进 Windows 光标处
 *
 *  设计要点
 *   1) 精度优先：端侧不做任何有损压缩/降噪/AGC 削波，只做模拟增益与直流阻断
 *   2) 不吞字头：麦克风常开 + 500ms 预滚环形缓冲 + 280ms 拖尾
 *   3) 屏幕不常亮：8s 变暗 / 15s 熄屏睡眠 / 90s 后进轻睡眠，任意键唤醒
 *   4) Flash 保命：WiFi 凭据不入 NVS；配置整块 blob + CRC 比对 + 15s 防抖；
 *      运行态放 RTC RAM；不挂载文件系统；无逐句日志
 * ===================================================================*/

#include <M5Cardputer.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include <esp_wifi.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <lwip/sockets.h>
#include <errno.h>

/* ----------------------- 首次烧录用的默认值 ----------------------- */
#define DEF_SSID      "YOUR_WIFI_SSID"
#define DEF_PASS      "YOUR_WIFI_PASSWORD"
#define DEF_HOST      ""          /* 留空 = UDP 自动发现 PC；也可写 "192.168.1.20" */
#define DEF_PORT      45454
#define DISCOVER_PORT 45455

/* ----------------------------- 音频参数 --------------------------- */
#define SAMPLE_RATE     16000
#define FRAME_SAMPLES   320                 /* 20 ms */
#define PREROLL_MS      500
#define PREROLL_SAMP    (SAMPLE_RATE*PREROLL_MS/1000)   /* 8000 -> 16 KB */
#define TAIL_MS         280
#define MIN_UTT_MS      320
#define MAX_UTT_MS      60000
#define RESPONSE_TIMEOUT_MS 45000           /* 45s 未收到识别进度才判定超时 */
#define RESPONSE_HARD_TIMEOUT_MS 180000     /* 推理线程完全卡死时最多等 3 分钟 */
#define STAGE_BYTES     (64*1024)           /* 发送 FIFO, 抗 2s Wi-Fi 抖动 */

/* ----------------------------- 行为开关 --------------------------- */
#define ENABLE_LIGHT_SLEEP 1
#define ENABLE_BLE_HID     0   /* 1 = 额外编译 BLE HID(纯ASCII)兜底通道 */

/* ----------------------------- 协议帧类型 ------------------------- */
#define F_HELLO  0x01
#define F_START  0x10
#define F_AUDIO  0x11
#define F_STOP   0x12
#define F_PING   0x13
#define F_CANCEL 0x14
#define F_KEY    0x15
#define R_TEXT   0x81
#define R_STAT   0x82
#define R_PONG   0x83
#define R_PART   0x84

/* =====================================================================
 *  配置：整块 blob 存 NVS，CRC 不变绝不落盘
 * ===================================================================*/
struct Cfg {
  uint32_t magic;            /* 'WVK1' */
  char     ssid[33];
  char     pass[65];
  char     host[16];
  uint16_t port;
  uint8_t  pga;              /* 0..10  -> 0..30 dB 模拟增益 */
  uint8_t  adcVol;           /* 0xBF = 0 dB, +0.5 dB/step   */
  uint8_t  bright;           /* 20/50/80/100 */
  uint8_t  lang;             /* 0 auto 1 zh 2 en 3 ja */
  uint8_t  handsFree;
  uint8_t  whisperMode;      /* 耳语增强 */
  uint8_t  recScreen;        /* 录音时是否点亮电平 UI */
  uint16_t dimSec, offSec;
  uint32_t commits;          /* 累计落盘次数（诊断用） */
  uint32_t crc;
};
static Cfg cfg;
static Preferences prefs;
static uint32_t cfgSavedCrc = 0, cfgDirtyAt = 0, cfgLastCommit = 0;
static bool     cfgDirty = false;

/* 运行态放 RTC SRAM：重启/轻睡眠保留，永不写 Flash */
RTC_DATA_ATTR static uint32_t rtcSrvIp   = 0;
RTC_DATA_ATTR static uint16_t rtcSrvPort = 0;
RTC_DATA_ATTR static uint32_t rtcBoots   = 0;
RTC_DATA_ATTR static uint8_t  rtcPga     = 0xFF;   /* 0xFF = 未初始化 */

static uint32_t crc32u(const uint8_t* d, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; i++) {
    c ^= d[i];
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (-(int32_t)(c & 1)));
  }
  return ~c;
}
static uint32_t cfgCrc() { return crc32u((const uint8_t*)&cfg, sizeof(Cfg) - 4); }

static void cfgDefaults() {
  memset(&cfg, 0, sizeof(cfg));
  cfg.magic = 0x314B5657;                    /* 'WVK1' */
  strncpy(cfg.ssid, DEF_SSID, sizeof(cfg.ssid) - 1);
  strncpy(cfg.pass, DEF_PASS, sizeof(cfg.pass) - 1);
  strncpy(cfg.host, DEF_HOST, sizeof(cfg.host) - 1);
  cfg.port = DEF_PORT;
  cfg.pga = 10;            /* +30 dB：耳语默认拉满，削波时自动回退 */
  cfg.adcVol = 0xCF;       /* 0xBF + 16 步 = +8 dB */
  cfg.bright = 80;
  cfg.lang = 1;            /* 中文；识别语言写死比 auto 更准 */
  cfg.handsFree = 0;
  cfg.whisperMode = 1;
  cfg.recScreen = 1;
  cfg.dimSec = 8;
  cfg.offSec = 15;
  cfg.commits = 0;
}

static void cfgLoad() {
  cfgDefaults();
  prefs.begin("wvk", true);                  /* 只读打开，不会产生写入 */
  size_t n = prefs.getBytesLength("c");
  if (n == sizeof(Cfg)) {
    Cfg t; prefs.getBytes("c", &t, sizeof(Cfg));
    uint32_t save = t.crc; t.crc = 0;
    uint32_t calc = crc32u((const uint8_t*)&t, sizeof(Cfg) - 4);
    t.crc = save;
    if (t.magic == 0x314B5657 && calc == save) cfg = t;
  }
  prefs.end();
  cfgSavedCrc = cfgCrc();
  if (rtcPga != 0xFF && rtcPga <= 10) cfg.pga = rtcPga;   /* 沿用上次运行值 */
}

static void cfgTouch() { cfgDirty = true; cfgDirtyAt = millis(); }

/* 真正落盘：仅当 CRC 变化时；一次一条 blob，最省 NVS 页 */
static bool cfgCommit(bool force) {
  uint32_t now = cfgCrc();
  if (now == cfgSavedCrc) { cfgDirty = false; return false; }
  if (!force && millis() - cfgLastCommit < 60000) return false;
  cfg.commits++;
  cfg.crc = crc32u((const uint8_t*)&cfg, sizeof(Cfg) - 4);
  prefs.begin("wvk", false);
  prefs.putBytes("c", &cfg, sizeof(Cfg));
  prefs.end();
  cfgSavedCrc = cfgCrc();
  cfgDirty = false;
  cfgLastCommit = millis();
  return true;
}
/* 防抖：最后一次改动 15 s 后才写，且两次写至少隔 60 s */
static void cfgTick() {
  if (cfgDirty && millis() - cfgDirtyAt > 15000) cfgCommit(false);
}

/* =====================================================================
 *  ES8311 麦克风增益（耳语识别最关键的一环）
 *  0x14: [4]=模拟麦克风使能, [3:0]=PGA 档位, 每档 3 dB, 0x1A = +30 dB
 *  0x17: ADC 数字音量, 0xBF = 0 dB, 每步 +0.5 dB (作用于 codec 内部 24bit 通路)
 * ===================================================================*/
#define ES8311_ADDR 0x18
static bool gainOk = false;

static bool es8311W(uint8_t reg, uint8_t val) {
  return M5.In_I2C.writeRegister8(ES8311_ADDR, reg, val, 400000);
}
static void applyMicGain() {
  uint8_t pga = cfg.pga > 10 ? 10 : cfg.pga;
  bool a = es8311W(0x14, (uint8_t)(0x10 | pga));
  bool b = es8311W(0x17, cfg.adcVol);
  gainOk = a && b;
  rtcPga = pga;
}
static inline int micGainDb() { return cfg.pga * 3 + (int)((cfg.adcVol - 0xBF) / 2); }

/* =====================================================================
 *  电池：ADC -> 中值 -> EMA -> OCV 曲线 -> 内阻补偿
 * ===================================================================*/
static float  vbatEma = 0;
static uint32_t vbatHist[9]; static uint8_t vbatIdx = 0; static bool vbatFull = false;
static uint32_t chgRefMv = 0, chgRefAt = 0; static bool charging = false;

static uint32_t rawVbatMv() {
  int32_t mv = M5.Power.getBatteryVoltage();      /* M5Unified: G10 分压 */
  if (mv <= 2000 || mv > 5000) mv = analogReadMilliVolts(10) * 2;
  return (uint32_t)mv;
}
static uint32_t battMv(bool loaded) {
  vbatHist[vbatIdx++ % 9] = rawVbatMv();
  if (vbatIdx >= 9) vbatFull = true;
  uint32_t s[9]; uint8_t n = vbatFull ? 9 : vbatIdx;
  memcpy(s, vbatHist, sizeof(uint32_t) * n);
  for (uint8_t i = 1; i < n; i++) { uint32_t k = s[i]; int j = i - 1; while (j >= 0 && s[j] > k) { s[j + 1] = s[j]; j--; } s[j + 1] = k; }
  uint32_t med = s[n / 2];
  vbatEma = vbatEma < 100 ? med : vbatEma + 0.15f * (med - vbatEma);
  uint32_t v = (uint32_t)vbatEma;
  if (loaded) v += 20;                    /* 130mA * ~0.15Ω 压降补偿 */
  return v;
}
static uint8_t battPct(uint32_t mv) {
  static const uint16_t V[] = {3200,3400,3500,3600,3650,3700,3750,3800,3850,3900,3950,4000,4050,4100,4150,4200};
  static const uint8_t  P[] = {   0,   4,  11,  24,  31,  38,  45,  52,  59,  66,  73,  80,  85,  90,  95, 100};
  if (mv <= V[0]) return 0;
  for (int i = 1; i < 16; i++)
    if (mv < V[i]) return P[i-1] + (uint8_t)((uint32_t)(mv - V[i-1]) * (P[i] - P[i-1]) / (V[i] - V[i-1]));
  return 100;
}
static void chargeTick(uint32_t mv) {
  uint32_t now = millis();
  if (!chgRefAt) { chgRefAt = now; chgRefMv = mv; }
  if (now - chgRefAt > 60000) {
    charging = (mv > chgRefMv + 30) || mv > 4220;
    chgRefAt = now; chgRefMv = mv;
  }
  if (mv > 4220) charging = true;
#if ARDUINO_USB_CDC_ON_BOOT
  if (Serial) charging = charging || mv > 4050;      /* USB 供电中 */
#endif
}

/* =====================================================================
 *  麦克风采集 + 预滚 + 电平
 * ===================================================================*/
static int16_t micRing[4][FRAME_SAMPLES];
static uint32_t enqIdx = 0, rdyIdx = 0;
static int16_t  preroll[PREROLL_SAMP];
static uint32_t prerollW = 0;
static bool     micOn = false;
static float    dcX1 = 0, dcY1 = 0;
static float    lvlPeak = 0, lvlRms = 0, noiseFloor = 0.002f;
static uint32_t clipAt = 0;

static void micStart() {
  if (micOn) return;
  M5Cardputer.Speaker.end();                  /* 喇叭与麦克风不能同时用 */
  auto mc = M5Cardputer.Mic.config();
  mc.sample_rate       = SAMPLE_RATE;
  mc.magnification     = 1;                   /* 不做端侧数字放大, 保留动态余量 */
  mc.noise_filter_level= 0;                   /* 降噪一律放到 PC 端做 */
  mc.over_sampling     = 1;
  mc.dma_buf_count     = 16;                  /* 512 ms DMA 余量, 扛网络抖动 */
  mc.dma_buf_len       = 512;
  mc.stereo            = false;
  M5Cardputer.Mic.config(mc);
  M5Cardputer.Mic.begin();
  applyMicGain();                             /* 必须在 begin 之后重写寄存器 */
  enqIdx = rdyIdx = 0; prerollW = 0; micOn = true;
}
static void micStop() {
  if (!micOn) return;
  M5Cardputer.Mic.end();
  micOn = false;
}

/* =====================================================================
 *  网络：TCP 帧 + 64KB 发送 FIFO + UDP 自动发现
 * ===================================================================*/
static WiFiClient cli;
static WiFiUDP    udp;
static uint8_t    stage[STAGE_BYTES];
static uint32_t   fifoHead = 0, fifoTail = 0;   /* head=写入, tail=已发出 */
static IPAddress  srvIp;
static uint16_t   srvPort = DEF_PORT;
static bool       srvKnown = false;
static uint32_t   lastDisc = 0, lastPing = 0, lastRx = 0;
static bool       linkWasUp = false;
static bool       linkDropFlag = false;

static inline uint32_t fifoUsed() { return fifoHead - fifoTail; }
static inline uint32_t fifoFree() { return STAGE_BYTES - fifoUsed(); }

static void netDrain();

static bool fifoPush(const uint8_t* d, uint32_t n) {
  if (fifoFree() < n) return false;
  for (uint32_t i = 0; i < n; i++) stage[(fifoHead + i) % STAGE_BYTES] = d[i];
  fifoHead += n;
  return true;
}
static bool sendFrame(uint8_t type, const void* p, uint16_t n) {
  uint8_t h[5] = {'C', 'P', type, (uint8_t)(n & 0xFF), (uint8_t)(n >> 8)};
  /* 先尽量清空旧数据，保证 STOP/ CANCEL 等控制帧不会被音频挤掉。 */
  if (fifoFree() < (uint32_t)n + 5) netDrain();
  if (fifoFree() < (uint32_t)n + 5) return false;
  fifoPush(h, 5);
  if (n) fifoPush((const uint8_t*)p, n);
  return true;
}
static void netDrain() {
  if (!cli.connected()) return;
  int fd = cli.fd();
  if (fd < 0) return;
  while (fifoUsed()) {
    uint32_t chunk = fifoUsed();
    uint32_t lin   = STAGE_BYTES - (fifoTail % STAGE_BYTES);
    if (chunk > lin) chunk = lin;
    if (chunk > 4096) chunk = 4096;
    int w = send(fd, &stage[fifoTail % STAGE_BYTES], chunk, MSG_DONTWAIT);
    if (w <= 0) {
      if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) cli.stop();
      break;
    }
    fifoTail += w;
  }
}
static void resetTxAndCancel() {
  fifoHead = fifoTail = 0;
  if (cli.connected()) {
    sendFrame(F_CANCEL, nullptr, 0);
    netDrain();
  }
}

/* 接收解析 */
static String lastText = "已就绪", statLine = "";
static uint32_t lastRttMs = 0, sendAt = 0, waitProgressAt = 0;
static String hist[6]; static uint8_t histN = 0;
static bool  newTextFlag = false;

static uint8_t  rxState = 0, rxType = 0;
static uint16_t rxLen = 0, rxGot = 0;
static char     rxBuf[1024];

static void onFrame(uint8_t t, char* p, uint16_t n) {
  p[n] = 0;
  lastRx = millis();
  if (t == R_TEXT || t == R_STAT || t == R_PART) waitProgressAt = lastRx;
  if (t == R_TEXT) {
    lastText = String(p);
    lastRttMs = millis() - sendAt;
    newTextFlag = true;
    for (int i = 5; i > 0; i--) hist[i] = hist[i - 1];
    hist[0] = lastText; if (histN < 6) histN++;
  } else if (t == R_STAT) {
    statLine = String(p);
  } else if (t == R_PART) {
    lastText = String(p) + " …";
    newTextFlag = true;
  }
}
static void netPoll() {
  while (cli.available()) {
    int c = cli.read(); if (c < 0) break;
    switch (rxState) {
      case 0: rxState = (c == 'C'); break;
      case 1: rxState = (c == 'P') ? 2 : 0; break;
      case 2: rxType = c; rxState = 3; break;
      case 3: rxLen = c; rxState = 4; break;
      case 4: rxLen |= (uint16_t)c << 8; rxGot = 0;
              if (rxLen > sizeof(rxBuf) - 1) { rxState = 0; }
              else rxState = rxLen ? 5 : (onFrame(rxType, rxBuf, 0), 0);
              break;
      case 5: rxBuf[rxGot++] = c;
              if (rxGot >= rxLen) { onFrame(rxType, rxBuf, rxLen); rxState = 0; }
              break;
    }
  }
}

static void discoverTick() {
  if (WiFi.status() != WL_CONNECTED) return;
  /* 先收上一轮的应答 */
  while (udp.parsePacket() > 0) {
    char b[32] = {0};
    udp.read(b, sizeof(b) - 1);
    if (!strncmp(b, "CPADV!", 6)) {
      srvIp = udp.remoteIP();
      srvPort = (uint16_t)atoi(b + 6); if (!srvPort) srvPort = DEF_PORT;
      srvKnown = true;
      rtcSrvIp = (uint32_t)srvIp; rtcSrvPort = srvPort;   /* 缓存到 RTC RAM, 不写 Flash */
    }
  }
  if (srvKnown || millis() - lastDisc < 1500) return;
  lastDisc = millis();
  udp.beginPacket(IPAddress(255, 255, 255, 255), DISCOVER_PORT);
  udp.write((const uint8_t*)"CPADV?", 6);
  udp.endPacket();
}
static void netTick() {
  bool connectedAtEntry = cli.connected();
  if (linkWasUp && !connectedAtEntry) {
    linkDropFlag = true;
    fifoHead = fifoTail = 0;
    rxState = rxGot = 0;
  }
  if (WiFi.status() != WL_CONNECTED) {
    if (connectedAtEntry || linkWasUp) {
      cli.stop();
      linkDropFlag = true;
      fifoHead = fifoTail = 0;
      rxState = rxGot = 0;
    }
    srvKnown = strlen(cfg.host) > 0;
    linkWasUp = false;
    return;
  }
  if (strlen(cfg.host) > 0) { srvIp.fromString(cfg.host); srvPort = cfg.port; srvKnown = true; }
  else if (!srvKnown && rtcSrvIp) { srvIp = IPAddress(rtcSrvIp); srvPort = rtcSrvPort; srvKnown = true; }
  else discoverTick();

  if (srvKnown && !cli.connected()) {
    static uint32_t lastTry = 0; static uint16_t backoff = 500;
    if (millis() - lastTry > backoff) {
      lastTry = millis();
      cli.stop();
      if (cli.connect(srvIp, srvPort, 800)) {
        cli.setNoDelay(true);
        backoff = 500;
        fifoHead = fifoTail = 0; rxState = 0;
        char hello[96];
        snprintf(hello, sizeof(hello), "dev=cardputer-adv;fw=1.0;sr=%d", SAMPLE_RATE);
        sendFrame(F_HELLO, hello, strlen(hello));
      } else {
        backoff = backoff < 8000 ? backoff * 2 : 8000;
        if (!strlen(cfg.host)) { srvKnown = false; rtcSrvIp = 0; }
      }
    }
  }
  if (cli.connected() && millis() - lastPing > 4000) {
    lastPing = millis(); sendFrame(F_PING, nullptr, 0);
  }
  netDrain();
  netPoll();
  bool connectedAtExit = cli.connected();
  if (linkWasUp && !connectedAtExit) {
    linkDropFlag = true;
    fifoHead = fifoTail = 0;
    rxState = rxGot = 0;
  }
  linkWasUp = connectedAtExit;
}

/* =====================================================================
 *  录音状态机
 * ===================================================================*/
enum St { ST_BOOT, ST_WIFI, ST_IDLE, ST_REC, ST_WAIT, ST_SETUP, ST_DIAG };
static St st = ST_BOOT;
static uint32_t recStart = 0, recStop = 0, recBytes = 0;
static bool tailing = false;

static bool startRec() {
  if (st == ST_REC) return false;
  if (st == ST_WAIT) { statLine = "识别中，请稍候"; return false; }
  if (st == ST_SETUP || st == ST_DIAG) return false;
  if (!cli.connected()) { statLine = "等待服务端连接"; return false; }
  micStart();
  char h[80];
  const char* L[] = {"auto", "zh", "en", "ja"};
  snprintf(h, sizeof(h), "sr=%d;gain=%d;lang=%s;wm=%d", SAMPLE_RATE, micGainDb(), L[cfg.lang & 3], cfg.whisperMode);
  if (!sendFrame(F_START, h, strlen(h))) {
    resetTxAndCancel();
    if (!cfg.handsFree) micStop();
    statLine = "发送失败，请检查网络";
    return false;
  }
  /* 预滚：把按键之前 500 ms 的音频先补进去 */
  uint32_t have = prerollW < PREROLL_SAMP ? prerollW : PREROLL_SAMP;
  uint32_t startPos = (prerollW + PREROLL_SAMP - have) % PREROLL_SAMP;
  for (uint32_t sent = 0; sent < have; ) {
    uint32_t n = have - sent; if (n > 512) n = 512;
    uint32_t p = (startPos + sent) % PREROLL_SAMP;
    if (p + n > PREROLL_SAMP) n = PREROLL_SAMP - p;
    if (!sendFrame(F_AUDIO, &preroll[p], n * 2)) {
      resetTxAndCancel();
      if (!cfg.handsFree) micStop();
      statLine = "网络拥塞，录音取消";
      return false;
    }
    sent += n;
  }
  recStart = millis(); recBytes = have * 2; tailing = false;
  st = ST_REC;
  statLine = "松开结束，正在采集";
  setCpuFrequencyMhz(240);
  WiFi.setSleep(false);
  return true;
}
static bool stopRec(bool cancel) {
  if (st != ST_REC) return false;
  uint32_t dur = millis() - recStart;
  bool sent = false;
  if (cancel || dur < MIN_UTT_MS) {
    sent = sendFrame(F_CANCEL, nullptr, 0);
    if (!sent) resetTxAndCancel();
    st = ST_IDLE;
    statLine = sent ? "已取消" : "取消失败，请检查网络";
  } else {
    sent = sendFrame(F_STOP, nullptr, 0);
    if (sent) {
      sendAt = millis();
      waitProgressAt = sendAt;
      st = ST_WAIT;
      statLine = "识别中，请稍候";
    } else {
      resetTxAndCancel();
      st = ST_IDLE;
      statLine = "结束帧发送失败";
    }
  }
  recStop = millis(); tailing = false;
  WiFi.setSleep(true);
  return sent;
}

/* 每 20 ms 一帧：DC 阻断 -> 电平 -> 预滚 -> (录音中) 入 FIFO */
static void processFrame(int16_t* f) {
  int32_t peak = 0; int64_t acc = 0;
  for (int i = 0; i < FRAME_SAMPLES; i++) {
    float x = (float)f[i];
    float y = x - dcX1 + 0.997f * dcY1;       /* 一阶高通, 去 MEMS 直流 */
    dcX1 = x; dcY1 = y;
    int32_t v = (int32_t)y;
    if (v > 32767) v = 32767; if (v < -32768) v = -32768;
    f[i] = (int16_t)v;
    int32_t a = v < 0 ? -v : v;
    if (a > peak) peak = a;
    acc += (int64_t)v * v;
  }
  lvlPeak = peak / 32768.0f;
  lvlRms  = sqrtf((float)acc / FRAME_SAMPLES) / 32768.0f;
  if (lvlPeak > 0.89f) clipAt = millis();

  /* 削波自动回退：连续 2 s 内有削波就降一档 */
  static uint32_t lastBack = 0;
  if (clipAt && millis() - clipAt < 2000 && millis() - lastBack > 2000 && cfg.pga > 0) {
    cfg.pga--; applyMicGain(); cfgTouch(); lastBack = millis();
  }
  /* 噪声地板：快降慢升，用于免提 VAD */
  if (lvlRms < noiseFloor) noiseFloor += 0.05f * (lvlRms - noiseFloor);
  else                     noiseFloor += 0.0015f * (lvlRms - noiseFloor);
  if (noiseFloor < 1e-5f) noiseFloor = 1e-5f;

  /* 预滚环形缓冲 */
  for (int i = 0; i < FRAME_SAMPLES; i++) preroll[(prerollW + i) % PREROLL_SAMP] = f[i];
  prerollW += FRAME_SAMPLES;

  if (st == ST_REC) {
    if (!sendFrame(F_AUDIO, f, FRAME_SAMPLES * 2)) {
      resetTxAndCancel();
      st = ST_IDLE;
      tailing = false;
      if (!cfg.handsFree) micStop();
      WiFi.setSleep(true);
      statLine = "网络拥塞，录音已取消";
    }
    recBytes += FRAME_SAMPLES * 2;
    if (millis() - recStart > MAX_UTT_MS) stopRec(false);
  }
}
static void micPump() {
  if (!micOn) return;
  while (enqIdx - rdyIdx < 3) {
    if (!M5Cardputer.Mic.record(micRing[enqIdx & 3], FRAME_SAMPLES, SAMPLE_RATE)) break;
    enqIdx++;
  }
  while (enqIdx - rdyIdx >= 3) { processFrame(micRing[rdyIdx & 3]); rdyIdx++; }
}

/* 免提模式下的设备端 VAD（耳语阈值放宽） */
static void vadTick() {
  if (!cfg.handsFree || st == ST_WAIT || st == ST_SETUP) return;
  static uint32_t quietAt = 0;
  float k = cfg.whisperMode ? 1.9f : 3.0f;
  bool voice = lvlRms > noiseFloor * k && lvlRms > (cfg.whisperMode ? 0.0009f : 0.0025f);
  if (st == ST_IDLE && voice && cli.connected()) { startRec(); quietAt = 0; }
  else if (st == ST_REC) {
    if (voice) quietAt = 0;
    else if (!quietAt) quietAt = millis();
    else if (millis() - quietAt > 900) stopRec(false);
  }
}

/* =====================================================================
 *  屏幕：绝不常亮
 * ===================================================================*/
static uint32_t lastAct = 0;
static uint8_t  scrState = 0;      /* 0 亮 1 暗 2 灭 */
static bool     uiDirty = true;

static void noteAct() {
  lastAct = millis();
  if (scrState != 0) {
    if (scrState == 2) { M5Cardputer.Display.wakeup(); }
    M5Cardputer.Display.setBrightness(map(cfg.bright, 0, 100, 0, 255));
    scrState = 0; uiDirty = true;
  }
}
static void screenTick() {
  uint32_t idle = millis() - lastAct;
  if (st == ST_REC && cfg.recScreen) { if (scrState) { noteAct(); } return; }
  if (scrState == 0 && idle > (uint32_t)cfg.dimSec * 1000) {
    M5Cardputer.Display.setBrightness(38); scrState = 1;
  } else if (scrState == 1 && idle > (uint32_t)cfg.offSec * 1000) {
    M5Cardputer.Display.setBrightness(0);
    M5Cardputer.Display.sleep();               /* 面板睡眠, 同时 G38 断 RGB LED */
    scrState = 2;
  }
}

/* =====================================================================
 *  UI 绘制（8bpp sprite，省一半内存；失败则直接画）
 * ===================================================================*/
static M5Canvas ui(&M5Cardputer.Display);
static bool spriteOk = false;

static size_t utf8SeqLen(uint8_t c) {
  if ((c & 0x80) == 0) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}
static uint16_t utf8Count(const String& s) {
  uint16_t n = 0;
  for (size_t i = 0; i < s.length(); ) {
    size_t step = utf8SeqLen((uint8_t)s[i]);
    if (i + step > s.length()) step = 1;
    i += step; n++;
  }
  return n;
}
static size_t utf8PrevStart(const String& s) {
  size_t i = s.length();
  if (!i) return 0;
  do { --i; } while (i && (((uint8_t)s[i] & 0xC0) == 0x80));
  return i;
}
static String fitUtf8Pixels(lgfx::LovyanGFX* g, const String& src, int maxPx,
                            bool fromTail, bool marker) {
  String out = src;
  bool clipped = false;
  while (out.length() && g->textWidth(out) > maxPx) {
    if (fromTail) {
      size_t step = utf8SeqLen((uint8_t)out[0]);
      if (step > out.length()) step = 1;
      out.remove(0, step);
    } else {
      out.remove(utf8PrevStart(out));
    }
    clipped = true;
  }
  if (!clipped || !marker) return out;
  String marked = fromTail ? String("...") + out : out + String("...");
  while (out.length() && g->textWidth(marked) > maxPx) {
    if (fromTail) {
      size_t step = utf8SeqLen((uint8_t)out[0]);
      if (step > out.length()) step = 1;
      out.remove(0, step);
    } else {
      out.remove(utf8PrevStart(out));
    }
    marked = fromTail ? String("...") + out : out + String("...");
  }
  return marked;
}
static const char* uiHint() {
  if (statLine.length()) return statLine.c_str();
  if (st == ST_WIFI) return "正在连接网络…";
  if (!cli.connected()) return srvKnown ? "正在连接服务端" : "正在搜索服务端";
  switch (st) {
    case ST_REC:  return "松开按键结束录音";
    case ST_WAIT: return "正在识别，请稍候";
    case ST_SETUP:return "修改后保存设置";
    case ST_DIAG: return "任意键返回主界面";
    default:      return cfg.handsFree ? "免提监听中，双击G0切换" : "按住G0或空格开始说话";
  }
}
static void drawChip(lgfx::LovyanGFX* g, int x, int y, int w, const char* text,
                     uint16_t bg, uint16_t fg) {
  g->fillRoundRect(x, y, w, 17, 4, bg);
  g->setFont(&fonts::efontCN_12);
  g->setTextColor(fg);
  g->drawString(fitUtf8Pixels(g, String(text), w - 8, false, false), x + 5, y + 2);
}

static uint16_t lvlColor(float dbfs) {
  if (dbfs > -6)  return TFT_RED;
  if (dbfs > -28) return TFT_GREEN;
  if (dbfs > -45) return TFT_YELLOW;
  return TFT_DARKGREY;
}
static void drawBatt(lgfx::LovyanGFX* g, int x, int y, uint8_t pct, bool chg) {
  uint16_t c = pct <= 10 ? TFT_RED : (pct <= 20 ? TFT_ORANGE : TFT_GREEN);
  g->drawRoundRect(x, y, 26, 12, 2, TFT_LIGHTGREY);
  g->fillRect(x + 26, y + 3, 2, 6, TFT_LIGHTGREY);
  int w = (24 * pct) / 100; if (w < 1 && pct > 0) w = 1;
  g->fillRect(x + 1, y + 1, w, 10, c);
  if (chg) { g->setTextColor(TFT_BLACK); g->drawString("+", x + 10, y + 1); }
}
static void drawUI() {
  if (scrState == 2) return;
  lgfx::LovyanGFX* g = spriteOk ? (lgfx::LovyanGFX*)&ui : (lgfx::LovyanGFX*)&M5Cardputer.Display;
  g->fillScreen(0x0841);
  g->setTextSize(1);

  /* ---- 顶栏：状态胶囊比一串小字更容易扫读 ---- */
  bool wifiOk = WiFi.status() == WL_CONNECTED;
  drawChip(g, 3, 2, 47, wifiOk ? "WiFi" : "离线",
           wifiOk ? 0x0320 : 0x2104, wifiOk ? TFT_GREEN : TFT_ORANGE);
  drawChip(g, 53, 2, 67, cli.connected() ? "已连接" : (srvKnown ? "连接中" : "搜索"),
           cli.connected() ? 0x0320 : 0x2104,
           cli.connected() ? TFT_GREEN : TFT_ORANGE);
  g->setFont(&fonts::efontCN_12);
  g->setTextColor(wifiOk ? TFT_LIGHTGREY : TFT_DARKGREY);
  g->setCursor(123, 4);
  g->printf(wifiOk ? "%ddBm" : "--", wifiOk ? WiFi.RSSI() : 0);

  uint32_t mv = battMv(st == ST_REC);
  chargeTick(mv);
  uint8_t pct = battPct(mv);
  drawBatt(g, 177, 2, pct, charging);
  g->setTextColor(pct <= 20 ? TFT_ORANGE : TFT_LIGHTGREY);
  g->setCursor(207, 4); g->printf("%d%%", pct);
  g->drawFastHLine(0, 22, 240, 0x39E7);

  /* ---- 主状态 ---- */
  const char* stateTxt[] = {"启动", "连接 Wi-Fi", "待机", "录音中", "识别中", "设置", "诊断"};
  uint16_t stateCol = st == ST_REC ? TFT_RED : (st == ST_WAIT ? TFT_YELLOW : TFT_WHITE);
  g->setFont(&fonts::efontCN_16);
  g->setTextColor(stateCol);
  g->drawString(stateTxt[st], 4, 27);
  drawChip(g, 145, 26, 40, cfg.handsFree ? "免提" : "PTT",
           cfg.handsFree ? 0x4010 : 0x1082, cfg.handsFree ? TFT_MAGENTA : TFT_CYAN);
  drawChip(g, 189, 26, 47, cfg.whisperMode ? "耳语" : "常规",
           cfg.whisperMode ? 0x4010 : 0x1082, cfg.whisperMode ? TFT_MAGENTA : TFT_CYAN);

  g->setFont(&fonts::efontCN_12);
  g->setTextColor(TFT_DARKGREY);
  g->setCursor(4, 47);
  const char* L[] = {"AUTO", "中", "EN", "JA"};
  g->printf("语言 %s    增益 %+ddB", L[cfg.lang & 3], micGainDb());

  /* ---- 电平条 ---- */
  float dbp = 20.0f * log10f(lvlPeak + 1e-6f);
  float dbr = 20.0f * log10f(lvlRms + 1e-6f);
  int bw = (int)((dbr + 60.0f) / 60.0f * 232.0f); if (bw < 0) bw = 0; if (bw > 232) bw = 232;
  g->drawRoundRect(3, 62, 234, 11, 3, 0x39E7);
  g->fillRoundRect(4, 63, bw, 9, 2, lvlColor(dbr));
  int pk = (int)((dbp + 60.0f) / 60.0f * 232.0f); if (pk > 232) pk = 232; if (pk < 0) pk = 0;
  g->drawFastVLine(4 + pk, 63, 9, TFT_WHITE);
  if (clipAt && millis() - clipAt < 1200) { g->setTextColor(TFT_RED); g->setCursor(199, 76); g->print("CLIP"); }
  g->setTextColor(TFT_DARKGREY); g->setCursor(3, 80);
  g->printf("%.0fdB  FIFO %lu%%", dbr, (unsigned long)(fifoUsed() * 100 / STAGE_BYTES));
  if (lastRttMs) { g->setCursor(187, 80); g->printf("%lums", (unsigned long)lastRttMs); }

  /* ---- 操作提示与结果：中文不再用 10px 字体挤在底栏 ---- */
  g->setTextColor(TFT_CYAN);
  g->setFont(&fonts::efontCN_12);
  g->drawString(fitUtf8Pixels(g, String(uiHint()), 234, false, false), 3, 91);
  g->drawFastHLine(0, 105, 240, 0x39E7);
  g->setTextColor(TFT_DARKGREY);
  g->drawString("最新结果", 3, 107);
  g->setTextColor(TFT_WHITE);
  g->setFont(&fonts::efontCN_14);
  g->drawString(fitUtf8Pixels(g, lastText.length() ? lastText : String("尚无结果"), 183, true, true), 54, 106);

  if (spriteOk) ui.pushSprite(0, 0);
}
static void drawSetup(int field, String* v) {
  lgfx::LovyanGFX* g = spriteOk ? (lgfx::LovyanGFX*)&ui : (lgfx::LovyanGFX*)&M5Cardputer.Display;
  g->fillScreen(0x0841);
  g->setFont(&fonts::efontCN_16);
  g->setTextColor(TFT_CYAN); g->drawString("网络设置", 4, 2);
  const char* names[3] = {"SSID", "密码", "服务器"};
  for (int i = 0; i < 3; i++) {
    int y = 22 + i * 27;
    g->drawRoundRect(3, y, 234, 23, 3, i == field ? TFT_YELLOW : 0x39E7);
    g->setFont(&fonts::efontCN_12);
    g->setTextColor(i == field ? TFT_YELLOW : TFT_DARKGREY);
    g->drawString(names[i], 9, y + 5);
    g->setTextColor(TFT_WHITE);
    String s = v[i];
    if (i == 1) { String m; for (uint16_t k = 0; k < utf8Count(s); k++) m += '*'; s = m; }
    s = fitUtf8Pixels(g, s, 150, true, true);
    g->drawString(s + (i == field ? "_" : ""), 70, y + 5);
  }
  g->setFont(&fonts::efontCN_12);
  g->setTextColor(TFT_DARKGREY); g->drawString("Enter 下一项   Fn+Enter 保存", 4, 108);
  g->drawString("Fn+` 退出设置", 4, 122);
  if (spriteOk) ui.pushSprite(0, 0);
}
static void drawDiag() {
  lgfx::LovyanGFX* g = spriteOk ? (lgfx::LovyanGFX*)&ui : (lgfx::LovyanGFX*)&M5Cardputer.Display;
  g->fillScreen(0x0841);
  g->setFont(&fonts::efontCN_16);
  g->setTextColor(TFT_CYAN); g->drawString("诊断", 4, 2);
  g->setFont(&fonts::efontCN_12); g->setTextColor(TFT_DARKGREY); g->drawString("任意键返回", 176, 5);
  g->setTextColor(TFT_WHITE);
  g->setFont(&fonts::efontCN_12);
  int y = 22;
  String line;
  line = "堆 "; line += (unsigned long)ESP.getFreeHeap(); line += " / 最低 "; line += (unsigned long)ESP.getMinFreeHeap();
  g->drawString(fitUtf8Pixels(g, line, 232, false, true), 4, y); y += 16;
  line = "IP "; line += WiFi.localIP().toString(); line += "  RSSI "; line += WiFi.RSSI();
  g->drawString(fitUtf8Pixels(g, line, 232, false, true), 4, y); y += 16;
  line = "服务 "; line += srvIp.toString(); line += ":"; line += srvPort; line += "  "; line += (cli.connected() ? "已连接" : "断开");
  g->drawString(fitUtf8Pixels(g, line, 232, false, true), 4, y); y += 16;
  g->setTextColor(TFT_GREEN);
  line = "NVS "; line += (unsigned long)cfg.commits; line += " 次  待写:"; line += (cfgDirty ? "是" : "否");
  g->drawString(fitUtf8Pixels(g, line, 232, false, true), 4, y); y += 16;
  g->setTextColor(TFT_WHITE);
  line = "增益 "; line += cfg.pga * 3; line += "dB + "; line += String((cfg.adcVol - 0xBF) * 0.5f, 1); line += "dB  "; line += (gainOk ? "OK" : "I2C失败");
  g->drawString(fitUtf8Pixels(g, line, 232, false, true), 4, y); y += 16;
  line = "启动 "; line += (unsigned long)rtcBoots; line += "  运行 "; line += (unsigned long)(millis() / 1000); line += "s";
  g->drawString(fitUtf8Pixels(g, line, 232, false, true), 4, y); y += 16;
  line = "FIFO "; line += (unsigned long)(fifoUsed() * 100 / STAGE_BYTES); line += "%  RTT "; line += (unsigned long)lastRttMs; line += "ms";
  g->drawString(fitUtf8Pixels(g, line, 232, false, true), 4, y);
  if (spriteOk) ui.pushSprite(0, 0);
}

/* =====================================================================
 *  轻睡眠（保持 Wi-Fi 关联，键盘 INT / G0 唤醒）
 * ===================================================================*/
#if ENABLE_LIGHT_SLEEP
static void maybeLightSleep() {
  if (st != ST_IDLE || cfg.handsFree || scrState != 2) return;
  if (millis() - lastAct < 90000) return;
  if (fifoUsed() || cfgDirty) return;
  gpio_wakeup_enable(GPIO_NUM_11, GPIO_INTR_LOW_LEVEL);   /* TCA8418 INT */
  gpio_wakeup_enable(GPIO_NUM_0,  GPIO_INTR_LOW_LEVEL);   /* G0 按钮 */
  esp_sleep_enable_gpio_wakeup();
  esp_sleep_enable_timer_wakeup(300000);                  /* 300 ms 心跳 */
  esp_light_sleep_start();
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO) noteAct();
  gpio_wakeup_disable(GPIO_NUM_11);
  gpio_wakeup_disable(GPIO_NUM_0);
}
#endif

/* =====================================================================
 *  键盘
 * ===================================================================*/
static bool prevPtt = false;
static uint32_t btnDownAt = 0, lastClickAt = 0;
static int  setField = 0; static String setVal[3];

static void enterSetup() {
  setVal[0] = cfg.ssid; setVal[1] = cfg.pass; setVal[2] = cfg.host;
  setField = 0; st = ST_SETUP; uiDirty = true;
}
static void saveSetup() {
  strncpy(cfg.ssid, setVal[0].c_str(), sizeof(cfg.ssid) - 1);
  cfg.ssid[sizeof(cfg.ssid) - 1] = 0;
  strncpy(cfg.pass, setVal[1].c_str(), sizeof(cfg.pass) - 1);
  cfg.pass[sizeof(cfg.pass) - 1] = 0;
  strncpy(cfg.host, setVal[2].c_str(), sizeof(cfg.host) - 1);
  cfg.host[sizeof(cfg.host) - 1] = 0;
  cfgCommit(true);                       /* 用户显式保存 -> 立即写一次 */
  cli.stop(); srvKnown = false; rtcSrvIp = 0;
  WiFi.disconnect(true, false);
  WiFi.begin(cfg.ssid, cfg.pass);
  st = ST_WIFI; statLine = "重新连接…";
}

static void keyTick() {
  M5Cardputer.update();

  /* --- PTT：G0 或空格长按 --- */
  bool ptt = M5Cardputer.BtnA.isPressed() || M5Cardputer.Keyboard.isKeyPressed(' ');
  if (st != ST_SETUP) {
    if (ptt && !prevPtt) {
      btnDownAt = millis(); noteAct();
      if (!cfg.handsFree) startRec();
    } else if (!ptt && prevPtt) {
      if (!cfg.handsFree) {
        tailing = true; recStop = millis();          /* 拖尾 280 ms 再收 */
      }
      if (millis() - btnDownAt < 250) {              /* 短按 = 双击检测 */
        if (millis() - lastClickAt < 400) { cfg.handsFree = !cfg.handsFree; cfgTouch(); statLine = cfg.handsFree ? "免提开" : "免提关"; }
        lastClickAt = millis();
      }
    }
    if (tailing && millis() - recStop > TAIL_MS) { tailing = false; stopRec(false); }
  }
  prevPtt = ptt;

  if (!M5Cardputer.Keyboard.isChange()) return;
  if (!M5Cardputer.Keyboard.isPressed()) return;
  bool wasDark = (scrState == 2);
  noteAct();
  uiDirty = true;
  if (wasDark) return;                    /* 熄屏后第一次按键只唤醒 */

  auto s = M5Cardputer.Keyboard.keysState();

  if (st == ST_DIAG) { st = ST_IDLE; return; }

  if (st == ST_SETUP) {
    if (s.fn && s.enter) { saveSetup(); return; }
    if (s.fn) { for (auto c : s.word) if (c == '`') { st = ST_IDLE; return; } }
    if (s.enter) { setField = (setField + 1) % 3; return; }
    if (s.del && setVal[setField].length()) setVal[setField].remove(setVal[setField].length() - 1);
    for (auto c : s.word) if (c >= 32 && c < 127 && setVal[setField].length() < 40) setVal[setField] += c;
    return;
  }

  if (s.fn) {
    for (auto c : s.word) {
      switch (c) {
        case ';': if (cfg.pga < 10) { cfg.pga++; applyMicGain(); cfgTouch(); } statLine = "增益 " + String(micGainDb()) + "dB"; break;
        case '.': if (cfg.pga > 0)  { cfg.pga--; applyMicGain(); cfgTouch(); } statLine = "增益 " + String(micGainDb()) + "dB"; break;
        case ',': cfg.lang = (cfg.lang + 3) % 4; cfgTouch(); statLine = "语言已切换"; break;
        case '/': cfg.lang = (cfg.lang + 1) % 4; cfgTouch(); statLine = "语言已切换"; break;
        case '`': if (st == ST_REC) stopRec(true); break;
        case 'b': cfg.bright = cfg.bright >= 100 ? 20 : (cfg.bright == 20 ? 50 : (cfg.bright == 50 ? 80 : 100));
                  cfgTouch(); M5Cardputer.Display.setBrightness(map(cfg.bright, 0, 100, 0, 255)); break;
        case 'w': enterSetup(); break;
        case 'd': st = ST_DIAG; break;
        case 's': statLine = cfgCommit(true) ? "已保存" : "无改动"; break;
        case 'z': statLine = sendFrame(F_KEY, "UNDO_LAST", 9) ? "撤销上一段" : "发送失败"; break;
        case 'r': cfg.recScreen = !cfg.recScreen; cfgTouch(); statLine = cfg.recScreen ? "录音亮屏" : "录音黑屏"; break;
      }
    }
    return;
  }
  if (s.tab) { cfg.whisperMode = !cfg.whisperMode; cfgTouch(); statLine = cfg.whisperMode ? "耳语增强 ON" : "耳语增强 OFF"; }
  if (s.enter) statLine = sendFrame(F_KEY, "ENTER", 5) ? "已发送回车" : "发送失败";
  if (s.del)   statLine = sendFrame(F_KEY, "BACKSPACE", 9) ? "已发送退格" : "发送失败";
}

/* =====================================================================
 *  setup / loop
 * ===================================================================*/
void setup() {
  auto c = M5.config();
  c.output_power = true;
  M5Cardputer.begin(c, true);
  M5Cardputer.Display.setRotation(1);
  M5Cardputer.Display.setBrightness(0);
  rtcBoots++;

  cfgLoad();
  M5Cardputer.Display.setBrightness(map(cfg.bright, 0, 100, 0, 255));

  ui.setColorDepth(8);          /* 8bpp = 32KB; 给 64KB 发送 FIFO 和音频缓冲让路 */
  spriteOk = ui.createSprite(240, 135) != nullptr;   /* 失败则退化为直接绘制 */

  M5Cardputer.Display.fillScreen(TFT_BLACK);
  M5Cardputer.Display.setFont(&fonts::efontCN_14);
  M5Cardputer.Display.setTextColor(TFT_CYAN);
  M5Cardputer.Display.drawString("Whisper Voice Keyboard", 10, 40);
  M5Cardputer.Display.setTextColor(TFT_DARKGREY);
  M5Cardputer.Display.drawString("按住 G0 或空格 说话", 10, 62);

  /* ---- 关键：禁止 Wi-Fi 协议栈把凭据写进 NVS ---- */
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  esp_wifi_set_storage(WIFI_STORAGE_RAM);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(true);
  WiFi.begin(cfg.ssid, cfg.pass);

  udp.begin(DISCOVER_PORT + 1);
  micStart();                      /* 立刻开麦，保证预滚缓冲随时有货 */
  lastAct = millis();
  st = ST_WIFI;
}

void loop() {
  keyTick();
  micPump();
  netTick();
  if ((st == ST_REC || st == ST_WAIT) && !cli.connected()) linkDropFlag = true;
  if (linkDropFlag) {
    linkDropFlag = false;
    if (st == ST_REC || st == ST_WAIT) {
      bool wasRecording = (st == ST_REC);
      st = ST_IDLE;
      tailing = false;
      if (wasRecording) micStop();
      WiFi.setSleep(true);
      statLine = "服务端断开，录音已取消";
      noteAct();
    }
  }
  vadTick();
  cfgTick();

  if (st == ST_WIFI && WiFi.status() == WL_CONNECTED) { st = ST_IDLE; statLine = ""; noteAct(); }
  if (st == ST_WIFI && millis() > 20000 && WiFi.status() != WL_CONNECTED && strlen(cfg.ssid) < 2) enterSetup();
  if (st == ST_WAIT && (millis() - waitProgressAt > RESPONSE_TIMEOUT_MS ||
                        millis() - sendAt > RESPONSE_HARD_TIMEOUT_MS)) {
    st = ST_IDLE; statLine = "识别超时，请重试"; tailing = false; noteAct();
  }
  if (newTextFlag) { newTextFlag = false; st = ST_IDLE; statLine = "识别完成"; noteAct(); }

  static String lastStatSeen;
  static uint32_t statChangedAt = 0;
  if (statLine != lastStatSeen) {
    lastStatSeen = statLine;
    statChangedAt = millis();
    uiDirty = true;
  }
  if (st == ST_IDLE && statLine.length() && millis() - statChangedAt > 3500) {
    statLine = "";
    lastStatSeen = "";
    uiDirty = true;
  }

  /* 空闲省电：关麦 -> 降频 */
  static uint32_t lastMicUse = 0;
  if (st == ST_REC || st == ST_WAIT || cfg.handsFree) lastMicUse = millis();
  if (micOn && !cfg.handsFree && millis() - lastMicUse > 60000 && millis() - lastAct > 60000) micStop();
  if (!micOn && (M5Cardputer.BtnA.isPressed() || millis() - lastAct < 1500)) micStart();

  static uint32_t lastFreq = 0;
  uint32_t want = (st == ST_REC || st == ST_WAIT) ? 240 : 80;
  if (want != lastFreq) { setCpuFrequencyMhz(want); lastFreq = want; }

  screenTick();
  static uint32_t lastDraw = 0;
  uint32_t period = (st == ST_REC) ? 80 : 250;
  if (scrState != 2 && (uiDirty || millis() - lastDraw > period)) {
    lastDraw = millis(); uiDirty = false;
    if (st == ST_SETUP) drawSetup(setField, setVal);
    else if (st == ST_DIAG) drawDiag();
    else drawUI();
  }

#if ENABLE_LIGHT_SLEEP
  maybeLightSleep();
#endif
  if (st != ST_REC) delay(2);
}
