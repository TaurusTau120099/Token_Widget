#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <ESP8266WebServer.h>
#include <WiFiUdp.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <EEPROM.h>
#include <time.h>
#include <sys/time.h>
#include "config.h"

TFT_eSPI tft = TFT_eSPI();
TFT_eSprite locSpr = TFT_eSprite(&tft);

// ---- DeepSeek ----
bool dsValid = false;
float dsValue = 0;
String dsUnit = "";
String dsName = "DeepSeek";   // 模型名称（上位机可改）

// ---- 每日余额变动 ----
float dayBase = 0;
bool dayBaseValid = false;
int lastResetYday = -1;

// ---- Weather ----
struct WeatherDay { char date[8]; char cond[12]; float tmax; float tmin; };
bool weatherValid = false;
String weatherLoc = "";
WeatherDay wd[3];

bool hostOnline = false;
bool inHttpClient = false;    // 出站自取 HTTP 进行中：netService 跳过入站 handleClient（防嵌套分配 OOM）
bool timeSynced = false;
unsigned long lastHostDataMs = 0;
unsigned long lastWifiTryMs = 0;
unsigned long lastSelfFetchMs = 0;
int lastSyncDay = -1;
char lastClockStr[48] = "";
char lastDateStr[48] = "";
int colScroll[3] = {0, 0, 0};   // 底部三列标签各自的滚动偏移
int balScroll = 0;              // 余额数字滚动偏移
bool balScrollMode = false;     // 余额数字超宽 → 滚动
unsigned long lastBalScrollMs = 0;
int deltaScroll = 0;            // 每日变动数字滚动偏移
bool deltaScrollMode = false;   // 每日变动数字超宽 → 滚动
unsigned long lastDeltaScrollMs = 0;
unsigned long lastLocScrollMs = 0;
bool dsChanged = false;
bool weatherChanged = false;
bool italicModel = false;     // 模型名称斜体（上位机独立开关）
bool italicWeather = false;   // 天气部分斜体：地址 / Today / Tomorrow（上位机独立开关）
bool flipVertical = false;    // 上下反转（分光棱镜用）：整屏上下镜像

const unsigned long HOST_TIMEOUT_MS       = 120UL * 1000UL;
const unsigned long WIFI_RETRY_MS         = 30UL * 1000UL;
const unsigned long WEATHER_SELF_INTERVAL_MS = 4UL * 3600UL * 1000UL;
unsigned long lastWeatherSelfMs = 0;

// ---- 开机进度动画 ----
bool bootDone = false;
char bootStatus[40] = "waiting host...";

// ---- 8266 自联网 WiFi 凭据（上位机下发 → 存 EEPROM，持久化）----
#define WIFI_STORE_MAGIC 0x54574D35UL
#define WIFI_MAX 5
#define WIFI_KEY_MAX 128
#define WIFI_BASE_MAX 96
#define WIFI_CITY_MAX 24
struct WifiEntry { char ssid[33]; char pass[65]; };
struct WifiStore {
  uint32_t magic;
  uint8_t count;
  uint8_t bootWaitSec;   // 0-60；0 = 不等上位机直接连 WiFi
  uint16_t refreshSec;   // 60-43200
  WifiEntry list[WIFI_MAX];
  char apiKey[WIFI_KEY_MAX];      // 上位机下发的 API Key（自取用；空=回退 config.h）
  char apiBase[WIFI_BASE_MAX];    // 订阅网址（如 https://api.deepseek.com；空=官方）
  char selfCity[WIFI_CITY_MAX];   // 自取天气英文城市（空=回退 config.h SELF_CITY）
  uint8_t selfKind;               // 自取供应商 0=deepseek 1=moonshot 2=siliconflow 3=openrouter
  uint8_t flipVertical;           // 显示上下反转（分光棱镜用）
};
WifiStore wifiStore;
bool wifiStoreValid = false;

// ---- 开机进度：5 段连续进度条（无分段线，完成阶段直接涂绿；当前段扫描表示进行中）----
// 里程碑：1=WiFi 已连  2=NTP 已校时  3=余额已取  4=天气已取  5=全部完成→主界面
#define BOOT_SEGS 5
const int BOOT_BAR_X = 40, BOOT_BAR_Y = 138, BOOT_BAR_W = 160, BOOT_BAR_H = 14;
const int BOOT_SEG_H = 10;
const int BOOT_BAR_IX = BOOT_BAR_X + 2;   // 42 内条起点
const int BOOT_BAR_IW = BOOT_BAR_W - 4;   // 156 内条宽度
const int BOOT_SEG_Y  = BOOT_BAR_Y + 2;   // 140
int bootSegDone = 0;
int bootSegAnim = 0;
unsigned long lastBootAnimMs = 0;
// 各阶段名义时长（ms）：当前段按经过时间从 0 渐满（单调，不回绕），不再反复“抽”
const unsigned long BOOT_STAGE_MS[BOOT_SEGS] = { 10000UL, 8000UL, 20000UL, 30000UL, 1000UL };
unsigned long bootStageStartMs = 0;

int bootSegX(int i) { return BOOT_BAR_IX + (i * BOOT_BAR_IW) / BOOT_SEGS; }   // 段边界 i=0..5

void drawBootSegments() {
  int doneX = (bootSegDone > 0) ? bootSegX(bootSegDone) : BOOT_BAR_IX;
  if (bootSegDone > 0) {                    // 已完成段连续涂绿（无分段线，不先清黑避免闪烁）
    tft.fillRect(BOOT_BAR_IX, BOOT_SEG_Y, doneX - BOOT_BAR_IX, BOOT_SEG_H, TFT_GREEN);
  }
  if (bootSegDone < BOOT_SEGS && bootSegAnim > 0) {   // 当前段内扫描
    tft.fillRect(doneX, BOOT_SEG_Y, bootSegAnim, BOOT_SEG_H, TFT_GREEN);
    int restX = doneX + bootSegAnim;
    int restW = (BOOT_BAR_IX + BOOT_BAR_IW) - restX;
    if (restW > 0) tft.fillRect(restX, BOOT_SEG_Y, restW, BOOT_SEG_H, TFT_BLACK);
  } else {
    int restW = (BOOT_BAR_IX + BOOT_BAR_IW) - doneX;
    if (restW > 0) tft.fillRect(doneX, BOOT_SEG_Y, restW, BOOT_SEG_H, TFT_BLACK);
  }
}

// 标记已完成里程碑数（0..5），只增不减
void bootProgress(int done) {
  if (bootDone) return;
  if (done > BOOT_SEGS) done = BOOT_SEGS;
  if (done <= bootSegDone) return;
  bootSegDone = done;
  bootSegAnim = 0;
  bootStageStartMs = millis();
  drawBootSegments();
}

// 当前段按阶段时长渐满（由 readSerial()/loop 节流驱动，阻塞等待期间也能动；单调不回绕）
void bootTick() {
  if (bootDone || bootSegDone >= BOOT_SEGS) return;
  unsigned long now = millis();
  if (now - lastBootAnimMs < 40) return;
  lastBootAnimMs = now;
  int x0 = bootSegX(bootSegDone), w = bootSegX(bootSegDone + 1) - x0;
  unsigned long el = now - bootStageStartMs;
  unsigned long dur = BOOT_STAGE_MS[bootSegDone];
  int target = (el >= dur) ? w : (int)((unsigned long)w * el / dur);   // 先截断，避免长时间停留在开机页乘法溢出
  if (target > w) target = w;
  if (target > bootSegAnim) {                          // 只增量画新增部分，不重画整段
    tft.fillRect(x0 + bootSegAnim, BOOT_SEG_Y, target - bootSegAnim, BOOT_SEG_H, TFT_GREEN);
    bootSegAnim = target;
  }
}

void setBootStatus(const char* s) {
  strncpy(bootStatus, s, sizeof(bootStatus) - 1);
  bootStatus[sizeof(bootStatus) - 1] = 0;
  if (!bootDone) {
    tft.fillRect(0, 162, 240, 34, TFT_BLACK);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.setFreeFont(&FreeSans12pt7b);          // 与 Desktop Widget 同字体同字号（FreeSans 12pt），不加粗
    if (tft.textWidth(bootStatus) <= 232) {
      tft.drawString(bootStatus, 120, 180);
    } else {
      tft.drawString(bootStatus, 120, 180, 2);   // 过长（如长 SSID）回退 font 2
    }
  }
}

// ---- 上下反转（分光棱镜用）：MY 位上下镜像 + 行偏移 80 ----
// ST7789 的 GRAM 是 240x320，240x240 屏显示 internal row 0..239。
// MY=1（页地址反转）后，写入行 y 会映射到内部行 319-y —— 必须有 rowstart=80 的补偿
// （即 y+80 -> 内部 239-y），否则 y<80 的写入落到屏外、顶部 0..79 也清不到
// （表现为：额度/天气镜像了，但时间留在原位置）。
// 做法：setRotation(2) 让 TFT_eSPI 配好 rowstart=80，再把 MADCTL 改回
// 只置 MY（0x88 = BGR|MY，去掉 180° 用的 MX）→ 纯上下镜像、不左右镜像。
// 改完地址映射后 GRAM 旧画面不会动 → 必须整屏重画一次。
void drawBootScreen();
void renderAll();
// 只设置显示方向 / MADCTL（不重画）：开机时先设好再画开机屏（避免画两遍）
void applyDisplayRotation() {
  if (flipVertical) {
    tft.setRotation(2);               // TFT_eSPI 设 rowstart=80 并写 MADCTL(MX|MY|BGR)
    tft.startWrite();
    tft.writecommand(0x36);           // MADCTL
    tft.writedata(0x08 | 0x80);       // BGR | MY：只上下镜像
    tft.endWrite();
  } else {
    tft.setRotation(0);               // 正常方向：MADCTL=BGR，偏移 0
  }
}

// 切换方向后整屏重画一次（改 MADCTL 不会挪动 GRAM 里的旧画面）
void applyDisplayFlip() {
  applyDisplayRotation();
  if (bootDone) {                     // 主界面：整屏重画（镜像后各区域位置一致）
    tft.fillScreen(TFT_BLACK);
    lastClockStr[0] = 0;
    lastDateStr[0] = 0;
    renderAll();
  } else {                            // 开机界面：重画并恢复进度段
    int keepDone = bootSegDone;
    drawBootScreen();
    if (keepDone > 0) bootProgress(keepDone);
  }
}

// ---- 开机底部横幅：黑底白字 + 红蓝斜条纹只落在字上 ----
// 条纹全部同角度（45°，左上→右下，按 q = x - y 划分条带）；宽度不等（4..10px）；数量不等（红 10 / 蓝 6）
// 分布：第一条出现在横幅约 36% 处；密度按半高斯（峰值在右端 x=214，σ=62）向右递增，
// 稀疏段红蓝混合 → 右侧最密处为红底（红段 5..14px 连续铺满）+ 蓝线（3..6px，间距不等）
// 用 16-bit sprite 做遮罩：先在 sprite 里画白色文字，再只对字形像素按条纹上色 → 黑底不受影响
#define BOOT_BAND_Y 204
#define BOOT_BAND_H 36

#define STRIPE_MAX 32
struct Stripe { int16_t q0, q1; uint16_t col; };
Stripe stripes[STRIPE_MAX];
int nStripes = 0;

void buildStripes() {
  uint32_t rng = 0x9E3779B9UL;
  nStripes = 0;
  const float cDense = 0.55f;
  int q = 82;   // 第一条出现在横幅约 36% 处

  // 1) 稀疏 / 过渡段：红蓝混合条带（宽 4..10 不等），间距随高斯密度减小
  while (q < 214 && nStripes < STRIPE_MAX) {
    float d = ((float)(q + 17) - 214.0f) / 62.0f;
    if (expf(-0.5f * d * d) >= cDense) break;
    rng = rng * 1664525UL + 1013904223UL;
    uint32_t r1 = (rng >> 16) & 0x7FFF;
    rng = rng * 1664525UL + 1013904223UL;
    uint32_t r2 = (rng >> 16) & 0x7FFF;
    int w = 4 + (int)(r1 % 7);
    int qe = q + w; if (qe > 214) qe = 214;
    stripes[nStripes].q0 = (int16_t)q;
    stripes[nStripes].q1 = (int16_t)qe;
    stripes[nStripes].col = (r2 % 100) < 58 ? TFT_RED : 0x033F;   // 红多蓝少
    nStripes++;
    float d2 = ((float)(q + w + 17) - 214.0f) / 62.0f;
    float cn = expf(-0.5f * d2 * d2);
    if (cn < 0.02f) cn = 0.02f;
    int gap = (int)(w * (1.0f - cn) / cn + 0.5f);
    if (gap < 1) gap = 1;
    q += w + gap;
  }

  // 2) 密集段（右侧）：红底（红段 5..14px 连续铺满）+ 蓝线（3..6px，间距不等；
  //    25% 概率不插蓝线 → 红块更宽，蓝线间距更不规则）
  while (q < 214 && nStripes < STRIPE_MAX) {
    rng = rng * 1664525UL + 1013904223UL;
    int rw = 5 + (int)(((rng >> 16) & 0x7FFF) % 10);
    int qe = q + rw; if (qe > 214) qe = 214;
    stripes[nStripes].q0 = (int16_t)q; stripes[nStripes].q1 = (int16_t)qe;
    stripes[nStripes].col = TFT_RED;
    nStripes++;
    q += rw;
    if (q >= 214 || nStripes >= STRIPE_MAX) break;
    rng = rng * 1664525UL + 1013904223UL;
    if ((((rng >> 16) & 0x7FFF) % 4) == 0) continue;   // 25% 不插蓝线
    rng = rng * 1664525UL + 1013904223UL;
    int bw = 3 + (int)(((rng >> 16) & 0x7FFF) % 4);   // 蓝线加粗 3 倍：3..6px
    int be = q + bw; if (be > 214) be = 214;
    stripes[nStripes].q0 = (int16_t)q; stripes[nStripes].q1 = (int16_t)be;
    stripes[nStripes].col = 0x033F;
    nStripes++;
    q += bw;
  }
}

void drawPoweredBanner() {
  TFT_eSprite spr(&tft);
  spr.setColorDepth(16);
  if (!spr.createSprite(240, BOOT_BAND_H)) {   // 内存不足 → 退回纯白字
    tft.setFreeFont(&FreeSansBoldOblique12pt7b);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString("Powered by S&Ss", 120, BOOT_BAND_Y + BOOT_BAND_H / 2);
    return;
  }
  spr.fillSprite(TFT_BLACK);
  spr.setFreeFont(&FreeSansBoldOblique12pt7b);
  spr.setTextDatum(MC_DATUM);
  spr.setTextColor(TFT_WHITE);
  spr.drawString("Powered by S&Ss", 120, BOOT_BAND_H / 2);

  buildStripes();
  for (int y = 0; y < BOOT_BAND_H; y++) {
    for (int x = 0; x < 240; x++) {
      if (spr.readPixel(x, y) == 0) continue;        // 黑底不画：条纹只在字上起作用
      int q = x - y;
      for (int k = 0; k < nStripes; k++) {
        if (q >= stripes[k].q0 && q < stripes[k].q1) {
          spr.drawPixel(x, y, stripes[k].col);
          break;
        }
      }
    }
  }
  spr.pushSprite(0, BOOT_BAND_Y);
  spr.deleteSprite();
}

void drawBootScreen() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setFreeFont(&FreeSansBold18pt7b);   // 标题放大加粗
  tft.drawString("Token Share", 120, 56);
  tft.setFreeFont(&FreeSansBold12pt7b);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString("Desktop Widget", 120, 92);
  tft.drawRect(BOOT_BAR_X, BOOT_BAR_Y, BOOT_BAR_W, BOOT_BAR_H, TFT_WHITE);
  bootSegDone = 0;
  bootSegAnim = 0;
  bootStageStartMs = millis();
  drawBootSegments();
  drawPoweredBanner();
  setBootStatus(bootStatus);
}

void loadWifiStore() {
  EEPROM.begin(1024);
  EEPROM.get(0, wifiStore);
  for (int i = 0; i < WIFI_MAX; i++) {
    wifiStore.list[i].ssid[32] = 0;
    wifiStore.list[i].pass[64] = 0;
  }
  wifiStore.apiKey[WIFI_KEY_MAX - 1] = 0;
  wifiStore.apiBase[WIFI_BASE_MAX - 1] = 0;
  wifiStore.selfCity[WIFI_CITY_MAX - 1] = 0;
  if (wifiStore.magic == WIFI_STORE_MAGIC) {
    wifiStoreValid = true;
    if (wifiStore.count > WIFI_MAX) wifiStore.count = 0;
    if (wifiStore.bootWaitSec > 60) wifiStore.bootWaitSec = 20;
    if (wifiStore.refreshSec < 60 || wifiStore.refreshSec > 43200) wifiStore.refreshSec = 180;
    if (wifiStore.selfKind > 3) wifiStore.selfKind = 0;
    wifiStore.flipVertical = wifiStore.flipVertical ? 1 : 0;
  } else {
    wifiStoreValid = false;
    memset(&wifiStore, 0, sizeof(wifiStore));
    wifiStore.bootWaitSec = 20;
    wifiStore.refreshSec = 180;
  }
  flipVertical = wifiStoreValid && wifiStore.flipVertical;
}

// ---------------- helpers ----------------
void ensureDayBase() {
  if (dsValid && !dayBaseValid) {
    dayBase = dsValue;
    dayBaseValid = true;
  }
}

// 每天凌晨 2 点把基准重置为当前余额（loop 10ms 一次，节流到 1s 检查一次）
void checkDailyBaseReset() {
  if (!timeSynced || !dsValid || !dayBaseValid) return;
  static unsigned long lastCheckMs = 0;
  unsigned long ms = millis();
  if (ms - lastCheckMs < 1000) return;
  lastCheckMs = ms;
  time_t now = time(nullptr);
  struct tm* tm = localtime(&now);
  if (tm->tm_hour >= 2 && tm->tm_yday != lastResetYday) {
    lastResetYday = tm->tm_yday;
    dayBase = dsValue;
    dsChanged = true;
    Serial.println("[day] base reset");
  }
}

void setupTimeZone() {
  setenv("TZ", "CST-8", 1);
  tzset();
}

void setClock(uint32_t ts) {
  struct timeval tv;
  tv.tv_sec = ts;
  tv.tv_usec = 0;
  settimeofday(&tv, NULL);
  timeSynced = true;
}

// 开机首次 + 每天 0 点对齐一次
void syncClockIfNeeded(uint32_t ts) {
  if (ts <= 1600000000) return;
  bool doSync = !timeSynced;
  if (timeSynced) {
    time_t now = time(nullptr);
    struct tm* tm = localtime(&now);
    if (tm->tm_hour == 0 && tm->tm_yday != lastSyncDay) doSync = true;
  }
  if (doSync) {
    setClock(ts);
    time_t now = time(nullptr);
    struct tm* tm = localtime(&now);
    lastSyncDay = tm->tm_yday;
    Serial.println("[clock] synced");
  }
}

void readSerial();   // 前置声明（阻塞等待期间穿插读串口）
void uiTick();       // 主界面 UI 刷新（时钟/滚动/状态栏），阻塞等待期间也由 readSerial 驱动

// ---------------- 后台 WiFi / NTP（非阻塞状态机）----------------
// 上位机（串口）优先——它快；主界面显示后仍偷偷把 WiFi 连上（不等上位机掉线），
// 上位机一掉线即可立刻走自取。所有等待都不阻塞主循环，界面（秒/滚动）保持刷新。
int wifiCandCount() {
  int n = 0;
  if (wifiStoreValid) {
    for (int i = 0; i < wifiStore.count && i < WIFI_MAX; i++)
      if (wifiStore.list[i].ssid[0]) n++;
  }
  return n + (int)(sizeof(WIFI_SSIDS) / sizeof(WIFI_SSIDS[0]));
}

bool wifiCandGet(int idx, const char*& ssid, const char*& pass) {
  if (wifiStoreValid) {
    for (int i = 0; i < wifiStore.count && i < WIFI_MAX; i++) {
      if (!wifiStore.list[i].ssid[0]) continue;
      if (idx == 0) { ssid = wifiStore.list[i].ssid; pass = wifiStore.list[i].pass; return true; }
      idx--;
    }
  }
  int n = (int)(sizeof(WIFI_SSIDS) / sizeof(WIFI_SSIDS[0]));
  if (idx >= 0 && idx < n) { ssid = WIFI_SSIDS[idx]; pass = WIFI_PASS; return true; }
  return false;
}

bool wifiTrying = false;
bool wifiModeSet = false;
int wifiTryIdx = 0;
unsigned long wifiTryStartMs = 0;

// 每个候选 SSID 给 10s；一轮全失败后等 WIFI_RETRY_MS 重新开始；连上后静默保持
void wifiService(unsigned long now, bool hostSilent) {
  if (!bootDone && !hostSilent) return;       // 还在等上位机，先不连 WiFi
  bool connected = (WiFi.status() == WL_CONNECTED);
  if (wifiTrying) {
    if (connected) {
      wifiTrying = false;
      wifiTryIdx = 0;                         // 以后掉线从第一个候选重来
      lastWifiTryMs = 0;
      Serial.printf("\nConnected -> %s\n", WiFi.localIP().toString().c_str());
      bootProgress(1);
      return;
    }
    if (now - wifiTryStartMs < 10000UL) return;   // 继续等这次尝试
    Serial.println();
    WiFi.disconnect();
    wifiTrying = false;                       // 超时 → 接着试下一个候选
    if (wifiTryIdx >= wifiCandCount()) lastWifiTryMs = now;   // 整轮结束时刻起算退避
  }
  if (connected) { bootProgress(1); return; }
  int total = wifiCandCount();
  if (total <= 0) return;
  if (wifiTryIdx >= total) {                  // 本轮试完 → 退避
    if (lastWifiTryMs != 0 && now - lastWifiTryMs < WIFI_RETRY_MS) return;
    wifiTryIdx = 0;
  }
  const char* ssid = nullptr;
  const char* pass = nullptr;
  if (!wifiCandGet(wifiTryIdx, ssid, pass)) { wifiTryIdx = 0; return; }
  if (!wifiModeSet) { WiFi.mode(WIFI_STA); wifiModeSet = true; delay(50); }
  WiFi.disconnect();
  WiFi.begin(ssid, pass);
  char st[40];
  snprintf(st, sizeof(st), "WiFi: %s", ssid);
  setBootStatus(st);                          // 仅开机界面时生效（与 Desktop Widget 同字体同字号，不加粗）
  Serial.printf("Trying WiFi [%s] ...\n", ssid);
  wifiTrying = true;
  wifiTryStartMs = now;
  wifiTryIdx++;
}

// SNTP 完成回调：由 settimeofday_cb 在 delay()/yield 时触发。
// 用它判断“本次 NTP 是否真的返回”，否则每日 0 点重对齐时 time() 本来就有效，
// 会在发出请求后立刻误判为已同步。
volatile bool ntpSyncFlag = false;
void onNtpSynced() { ntpSyncFlag = true; }

bool ntpPending = false;
unsigned long lastNtpKickMs = 0;

// 非阻塞 NTP：发起后主循环轮询回调标志；8s 超时放弃（保留原状态）
void ntpService(unsigned long now) {
  if (WiFi.status() != WL_CONNECTED) return;
  if (ntpPending) {
    if (ntpSyncFlag) {
      ntpPending = false;
      timeSynced = (time(nullptr) > 1600000000);
      if (timeSynced) {
        time_t t = time(nullptr);
        struct tm* tm = localtime(&t);
        lastSyncDay = tm->tm_yday;
        Serial.println("[ntp] synced");
        bootProgress(2);
      }
    } else if (now - lastNtpKickMs > 8000UL) {
      ntpPending = false;
      if (time(nullptr) > 1600000000) {       // 超时但时钟本身有效（RTC / 上位机给过）
        timeSynced = true;
        time_t t = time(nullptr);
        struct tm* tm = localtime(&t);
        lastSyncDay = tm->tm_yday;
      }
    }
    return;
  }
  bool need = false;
  if (!timeSynced) {
    need = true;                              // 开机首次校时
  } else {
    time_t tt = time(nullptr);
    if (tt > 1600000000) {
      struct tm* tm = localtime(&tt);
      if (tm->tm_hour == 0 && tm->tm_yday != lastSyncDay) need = true;   // 每天 0 点重对齐
    }
  }
  if (need && (lastNtpKickMs == 0 || now - lastNtpKickMs > 5000UL)) {
    if (!bootDone) setBootStatus("NTP sync...");
    ntpSyncFlag = false;
    configTime(8 * 3600, 0, "ntp.aliyun.com", "pool.ntp.org", "time.nist.gov");
    ntpPending = true;
    lastNtpKickMs = now;
    Serial.println("[ntp] request");
  }
}

// 出站 HTTP 请求期间置位 inHttpClient（RAII，所有 return 自动复位）：
// 此时 netService 不处理入站 POST /push —— 避免在 BearSSL 客户端/缓冲区存活时
// 嵌套分配 String/JsonDocument 甚至 renderAll，ESP8266 堆紧张时会 OOM。
struct InHttpGuard {
  InHttpGuard() { inHttpClient = true; }
  ~InHttpGuard() { inHttpClient = false; }
};

// 极简 HTTP GET（HTTP/1.0，避免 chunked 编码）：HTTP 200 时 body 为响应体。
// bearer 非空时附带 Authorization 头。读循环穿插读串口（上位机恢复立即放弃）+ 15s 总超时。
template <typename ClientT>
bool httpGetVia(ClientT& c, const char* host, uint16_t port, const String& path, String& body,
                const char* bearer = nullptr) {
  InHttpGuard httpGuard;
  unsigned long t0 = millis();
  if (!c.connect(host, port)) return false;
  unsigned long tConn = millis() - t0;   // connect 是同步阻塞的（DNS + TCP + TLS 握手）
  c.print("GET ");
  c.print(path);
  c.print(" HTTP/1.0\r\n");   // 1.0：避免服务器用 chunked 编码（我们的极简读取器不解析 chunk）
  c.printf("Host: %s\r\n", host);
  c.print("User-Agent: ESP8266\r\nAccept: application/json\r\n");
  if (bearer && bearer[0]) c.printf("Authorization: Bearer %s\r\n", bearer);
  c.print("Connection: close\r\n\r\n");
  body = "";
  bool bodyStarted = false;
  int status = 0;
  String curLine = "";
  while (c.connected() || c.available()) {
    readSerial();
    if (hostOnline) { c.stop(); return false; }   // 上位机恢复 → 放弃自取
    if (millis() - t0 > 15000UL) break;           // 总超时
    bool got = false;
    // 只读已经到达的字节、按 '\n' 切行：不用 readStringUntil —— 最后一行没有换行符且
    // 服务器已关连接时，readStringUntil 会白等满 setTimeout(12s) 才返回（界面卡 12s 的元凶）
    while (c.available()) {
      int ch = c.read();
      if (ch < 0) break;
      got = true;
      if (ch == '\n') {
        String line = curLine;
        curLine = "";
        line.trim();
        if (!bodyStarted) {
          if (line.startsWith("HTTP/")) status = line.substring(9, 12).toInt();
          else if (line.length() == 0) bodyStarted = true;
        } else body += line;
      } else if (ch != '\r' && curLine.length() < 4096) {
        curLine += (char)ch;
      }
    }
    if (!got) delay(1);   // 无数据让出 CPU
  }
  if (curLine.length() > 0) {          // 收尾：最后一行可能没有换行符
    curLine.trim();
    if (bodyStarted) body += curLine;
  }
  c.stop();
  Serial.printf("[http] %s connect=%lums total=%lums\n", host, tConn, millis() - t0);
  return status == 200;
}

// TLS 会话缓存：同一 host 第二次连接可走会话恢复（免完整握手）→ 大幅缩短卡顿
// 每个 host 单独一个 Session（会话参数与服务器绑定）
BearSSL::Session tlsSessDs;    // 余额 host
BearSSL::Session tlsSessGeo;   // Open-Meteo 地理编码
BearSSL::Session tlsSessWx;    // Open-Meteo 预报

// 解析订阅网址：scheme://host[:port][/path]（scheme 省略按 https；端口省略按 443/80）
bool parseBaseUrl(const char* base, bool& https, char* host, size_t hostSz, uint16_t& port, String& path) {
  https = true;
  port = 443;
  const char* p = base;
  if (strncmp(p, "https://", 8) == 0) {
    p += 8;
  } else if (strncmp(p, "http://", 7) == 0) {
    https = false;
    port = 80;
    p += 7;
  }
  size_t hl = 0;
  while (p[hl] && p[hl] != '/' && p[hl] != ':') hl++;
  if (hl == 0 || hl >= hostSz) return false;
  memcpy(host, p, hl);
  host[hl] = 0;
  p += hl;
  if (*p == ':') {
    p++;
    long pv = 0;
    while (*p >= '0' && *p <= '9') { pv = pv * 10 + (*p - '0'); p++; }
    if (pv > 0 && pv < 65536) port = (uint16_t)pv;
  }
  path = p;
  while (path.length() > 0 && path.charAt(path.length() - 1) == '/') path.remove(path.length() - 1);
  return true;
}

// JSON 数字或字符串数字 → float
float jsonToFloat(JsonVariant v) {
  if (v.is<const char*>()) return atof(v.as<const char*>());
  return v.as<float>();
}

bool fetchDeepSeekSelf() {
  setBootStatus("loading data...");
  // 自取用 API 地址/Key/供应商：优先上位机下发（EEPROM），空则回退 config.h
  const char* base = wifiStore.apiBase[0] ? wifiStore.apiBase : "https://api.deepseek.com";
  const char* key = wifiStore.apiKey[0] ? wifiStore.apiKey : DEEPSEEK_API_KEY;
  bool https;
  char host[80];
  uint16_t port;
  String basePath;
  if (!parseBaseUrl(base, https, host, sizeof(host), port, basePath)) return false;

  uint8_t kind = wifiStoreValid ? wifiStore.selfKind : 0;
  const char* ep = "/user/balance";              // deepseek / 自定义（兼容格式）
  if (kind == 1) ep = "/v1/users/me/balance";    // moonshot
  else if (kind == 2) ep = "/v1/user/info";      // siliconflow
  else if (kind == 3) ep = "/v1/credits";        // openrouter
  String path = basePath + ep;

  String body;
  bool ok;
  if (https) {
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(12000);
    client.setBufferSizes(2048, 512);
    client.setSession(&tlsSessDs);   // TLS 会话恢复：第二次起握手大幅缩短
    ok = httpGetVia(client, host, port, path, body, key);
  } else {
    WiFiClient client;
    client.setTimeout(8000);
    ok = httpGetVia(client, host, port, path, body, key);
  }
  if (!ok) return false;   // 失败保留上次有效值，不抹成 N/A

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) return false;
  float val = 0;
  String unit = "CNY";
  if (kind == 1) {         // moonshot: data.available_balance
    JsonObject data = doc["data"].as<JsonObject>();
    if (data.isNull() || data["available_balance"].isNull()) return false;
    val = jsonToFloat(data["available_balance"]);
    unit = (strstr(host, "moonshot.ai") || strstr(host, "moonshot.com")) ? "USD" : "CNY";
  } else if (kind == 2) {  // siliconflow: data.totalBalance
    JsonObject data = doc["data"].as<JsonObject>();
    if (data.isNull() || data["totalBalance"].isNull()) return false;
    val = jsonToFloat(data["totalBalance"]);
    unit = "CNY";
  } else if (kind == 3) {  // openrouter: data.total_credits - data.total_usage
    JsonObject data = doc["data"].as<JsonObject>();
    if (data.isNull() || data["total_credits"].isNull() || data["total_usage"].isNull()) return false;
    val = jsonToFloat(data["total_credits"]) - jsonToFloat(data["total_usage"]);
    unit = "USD";
  } else {                 // deepseek: balance_infos[0].total_balance
    JsonArray infos = doc["balance_infos"].as<JsonArray>();
    if (infos.isNull() || infos.size() == 0) return false;
    JsonObject first = infos[0].as<JsonObject>();
    if (first["total_balance"].isNull()) return false;
    val = jsonToFloat(first["total_balance"]);
    unit = first["currency"] | "CNY";
  }
  dsValue = val;
  dsUnit = unit;
  dsValid = true;
  dsChanged = true;
  ensureDayBase();
  bootProgress(3);
  Serial.printf("[self] DeepSeek %.2f %s\n", dsValue, dsUnit.c_str());
  return true;
}

// ---------- 8266 自行联网：天气自取（上位机关闭时） ----------

String urlEncode(const char* s) {
  String out;
  const char* hex = "0123456789ABCDEF";
  for (; *s; s++) {
    char c = *s;
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else {
      out += '%';
      out += hex[(uint8_t)c >> 4];
      out += hex[(uint8_t)c & 0x0F];
    }
  }
  return out;
}

// WMO 天气代码 → 短标签（与上位机保持一致）
const char* weatherLabelSelf(int code) {
  if (code == 0) return "Sun";
  if (code == 1) return "Clr";
  if (code == 2) return "PCld";
  if (code == 3) return "Cld";
  if (code == 45 || code == 48) return "Fog";
  if (code >= 51 && code <= 57) return "Drzl";
  if (code >= 61 && code <= 67) return "Rain";
  if (code >= 71 && code <= 77) return "Snow";
  if (code >= 80 && code <= 82) return "Shwr";
  if (code == 85 || code == 86) return "Snow";
  if (code >= 95 && code <= 99) return "Strm";
  return "?";
}

bool httpsGetSelf(const char* host, const String& path, String& body, BearSSL::Session& sess) {
  WiFiClientSecure c;
  c.setInsecure();
  c.setTimeout(12000);
  c.setBufferSizes(2048, 512);
  c.setSession(&sess);   // TLS 会话恢复
  return httpGetVia(c, host, 443, path, body);
}

bool httpGetPlain(const char* host, const String& path, String& body) {
  WiFiClient c;
  c.setTimeout(8000);
  return httpGetVia(c, host, 80, path, body);
}

// 8266 自行获取三天天气：SELF_CITY（英文）→ 地理编码；留空 → IP 定位；再查 Open-Meteo 预报
bool fetchWeatherSelf() {
  setBootStatus("loading weather...");
  float lat = 0, lon = 0;
  char locName[24];
  locName[0] = 0;

  const char* selfCity = wifiStore.selfCity[0] ? wifiStore.selfCity : SELF_CITY;
  if (selfCity[0]) {
    String path = String("/v1/search?name=") + urlEncode(selfCity) +
                  "&count=1&language=en&format=json";
    String body;
    if (!httpsGetSelf("geocoding-api.open-meteo.com", path, body, tlsSessGeo)) {
      Serial.println("[self] wx fail: geocode http");
      return false;
    }
    JsonDocument doc;
    if (deserializeJson(doc, body) != DeserializationError::Ok) {
      Serial.println("[self] wx fail: geocode json");
      return false;
    }
    JsonArray res = doc["results"].as<JsonArray>();
    if (res.isNull() || res.size() == 0) {
      Serial.println("[self] wx fail: geocode empty");
      return false;
    }
    lat = res[0]["latitude"].as<float>();
    lon = res[0]["longitude"].as<float>();
    const char* nm = res[0]["name"] | "";
    strncpy(locName, nm, sizeof(locName) - 1);
    locName[sizeof(locName) - 1] = 0;
  } else {
    String body;
    if (!httpGetPlain("ip-api.com", "/json/?fields=status,city,lat,lon", body)) {
      Serial.println("[self] wx fail: ipgeo http");
      return false;
    }
    JsonDocument doc;
    if (deserializeJson(doc, body) != DeserializationError::Ok) {
      Serial.println("[self] wx fail: ipgeo json");
      return false;
    }
    if (strcmp(doc["status"] | "", "success") != 0) {
      Serial.println("[self] wx fail: ipgeo status");
      return false;
    }
    lat = doc["lat"].as<float>();
    lon = doc["lon"].as<float>();
    const char* nm = doc["city"] | "";
    strncpy(locName, nm, sizeof(locName) - 1);
    locName[sizeof(locName) - 1] = 0;
  }
  if (lat == 0 && lon == 0) {
    Serial.println("[self] wx fail: latlon");
    return false;
  }

  String path = String("/v1/forecast?latitude=") + String(lat, 4) +
                "&longitude=" + String(lon, 4) +
                "&daily=temperature_2m_max,temperature_2m_min,weathercode"
                "&timezone=auto&past_days=1&forecast_days=2";
  String body;
  if (!httpsGetSelf("api.open-meteo.com", path, body, tlsSessWx)) {
    Serial.println("[self] wx fail: forecast http");
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    Serial.printf("[self] wx fail: forecast json (%d) %.80s\n", body.length(), body.c_str());
    return false;
  }
  JsonObject daily = doc["daily"].as<JsonObject>();
  JsonArray times = daily["time"].as<JsonArray>();
  JsonArray tmax = daily["temperature_2m_max"].as<JsonArray>();
  JsonArray tmin = daily["temperature_2m_min"].as<JsonArray>();
  JsonArray codes = daily["weathercode"].as<JsonArray>();
  if (times.isNull() || times.size() < 3 || tmax.isNull() || tmin.isNull() || codes.isNull()) {
    Serial.println("[self] wx fail: forecast parse");
    return false;
  }

  String newLoc = String(locName);
  for (unsigned i = 0; i < newLoc.length(); i++) {
    if ((uint8_t)newLoc[i] < 32 || (uint8_t)newLoc[i] > 126) newLoc[i] = '?';
  }

  WeatherDay nwd[3];
  for (int i = 0; i < 3; i++) {
    const char* dt = times[i] | "";
    int len = strlen(dt);
    const char* mmdd = (len >= 10) ? dt + 5 : dt;   // "2026-12-28" → "12-28"
    strncpy(nwd[i].date, mmdd, 7);
    nwd[i].date[7] = 0;
    int code = codes[i] | -1;
    const char* cd = weatherLabelSelf(code);
    strncpy(nwd[i].cond, cd, 11);
    nwd[i].cond[11] = 0;
    nwd[i].tmax = tmax[i] | 0.0f;
    nwd[i].tmin = tmin[i] | 0.0f;
  }

  bool diff = !weatherValid;
  if (newLoc != weatherLoc) diff = true;
  for (int i = 0; i < 3; i++) {
    if (strcmp(nwd[i].date, wd[i].date) != 0 || strcmp(nwd[i].cond, wd[i].cond) != 0 ||
        nwd[i].tmax != wd[i].tmax || nwd[i].tmin != wd[i].tmin) diff = true;
  }
  if (diff) {
    weatherLoc = newLoc;
    for (int i = 0; i < 3; i++) wd[i] = nwd[i];
    weatherChanged = true;
  }
  weatherValid = true;
  bootProgress(4);
  Serial.printf("[self] weather %s %s %s %.0f/%.0f\n", weatherLoc.c_str(), wd[1].date,
                wd[1].cond, wd[1].tmax, wd[1].tmin);
  return true;
}

void applyHostJson(const String& json) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, json);
  if (err) {
    Serial.printf("[serial] bad json len=%d err=%s\n", json.length(), err.c_str());
    return;
  }
  hostOnline = true;
  lastHostDataMs = millis();

  uint32_t ts = doc["ts"] | 0;
  syncClockIfNeeded(ts);

  const char* dsAmt = doc["deepseek"]["amount"] | "";   // 注意：不能用 | nullptr（AJ7 会推导成 nullptr_t 重载，恒返回空）
  if (dsAmt[0]) {
    float newVal = atof(dsAmt);
    String newUnit = doc["deepseek"]["unit"] | "CNY";
    if (!dsValid || newVal != dsValue || newUnit != dsUnit) dsChanged = true;
    dsValid = true;
    dsValue = newVal;
    dsUnit = newUnit;
    ensureDayBase();
  }

  const char* model = doc["model"] | "";
  if (model[0]) {
    String n = String(model);
    if (n != dsName) { dsName = n; dsChanged = true; }
  }

  // ---- 上位机下发的 8266 自联网设置（WiFi×5 / 开机等待 / 刷新频率）→ 存 EEPROM ----
  {
    bool changed = false;
    JsonArray wl = doc["wifi"].as<JsonArray>();
    if (!wl.isNull()) {
      WifiEntry nl[WIFI_MAX];
      memset(nl, 0, sizeof(nl));
      uint8_t n = 0;
      for (JsonObject e : wl) {
        if (n >= WIFI_MAX) break;
        const char* es = e["ssid"] | "";
        if (!es[0]) continue;
        strncpy(nl[n].ssid, es, 32);
        const char* ep = e["pass"] | "";
        strncpy(nl[n].pass, ep, 64);
        n++;
      }
      if (!wifiStoreValid || n != wifiStore.count || memcmp(nl, wifiStore.list, sizeof(nl)) != 0) {
        memcpy(wifiStore.list, nl, sizeof(nl));
        wifiStore.count = n;
        changed = true;
      }
    }
    int bw = doc["boot_wait"] | -1;
    if (bw >= 0) {
      if (bw > 60) bw = 60;
      if (bw != (int)wifiStore.bootWaitSec) { wifiStore.bootWaitSec = (uint8_t)bw; changed = true; }
    }
    long rs = doc["refresh"] | 0;
    if (rs > 0) {
      if (rs < 60) rs = 60;
      if (rs > 43200) rs = 43200;
      if (rs != (long)wifiStore.refreshSec) { wifiStore.refreshSec = (uint16_t)rs; changed = true; }
    }
    JsonObject self = doc["self"].as<JsonObject>();
    if (!self.isNull()) {
      const char* sk = self["key"] | "";
      const char* sb = self["base"] | "";
      const char* sc = self["city"] | "";
      const char* kd = self["kind"] | "";
      if (strcmp(sk, wifiStore.apiKey) != 0) { strncpy(wifiStore.apiKey, sk, WIFI_KEY_MAX - 1); wifiStore.apiKey[WIFI_KEY_MAX - 1] = 0; changed = true; }
      if (strcmp(sb, wifiStore.apiBase) != 0) { strncpy(wifiStore.apiBase, sb, WIFI_BASE_MAX - 1); wifiStore.apiBase[WIFI_BASE_MAX - 1] = 0; changed = true; }
      if (sc[0] && strcmp(sc, wifiStore.selfCity) != 0) { strncpy(wifiStore.selfCity, sc, WIFI_CITY_MAX - 1); wifiStore.selfCity[WIFI_CITY_MAX - 1] = 0; changed = true; }
      uint8_t nk = 0;
      if (strcmp(kd, "moonshot") == 0) nk = 1;
      else if (strcmp(kd, "siliconflow") == 0) nk = 2;
      else if (strcmp(kd, "openrouter") == 0) nk = 3;
      if (nk != wifiStore.selfKind) { wifiStore.selfKind = nk; changed = true; }
    }
    if (!doc["flip_vertical"].isNull()) {
      uint8_t fv = (doc["flip_vertical"] | false) ? 1 : 0;
      if (fv != wifiStore.flipVertical) { wifiStore.flipVertical = fv; changed = true; }
    }
    if (changed) {
      wifiStore.magic = WIFI_STORE_MAGIC;
      EEPROM.put(0, wifiStore);
      EEPROM.commit();
      wifiStoreValid = true;
      Serial.print("[cfg] saved wifi=");
      Serial.print((int)wifiStore.count);
      Serial.print(" bootwait=");
      Serial.print((int)wifiStore.bootWaitSec);
      Serial.print(" refresh=");
      Serial.println((int)wifiStore.refreshSec);
    }
  }

  // 显示上下反转（分光棱镜）：与下发/EEPROM 保持一致，变化立即整屏上下镜像
  bool fvNow = wifiStoreValid && wifiStore.flipVertical;
  if (fvNow != flipVertical) {
    flipVertical = fvNow;
    applyDisplayFlip();
    Serial.printf("[flip] %s\n", flipVertical ? "on" : "off");
  }

  bool legacy = doc["italic"] | false;          // 兼容旧版单一 italic 字段
  bool im = doc["italic_model"] | legacy;
  bool iw = doc["italic_weather"] | legacy;
  if (im != italicModel) { italicModel = im; dsChanged = true; }
  if (iw != italicWeather) { italicWeather = iw; weatherChanged = true; }

  JsonArray days = doc["weather"]["days"].as<JsonArray>();
  if (!days.isNull() && days.size() >= 3) {
    // 全字段比对：地址 / 日期 / 天气类型 / 温度任一变化都触发重绘
    bool diff = !weatherValid;
    String newLoc = doc["weather"]["location"] | "";
    for (unsigned i = 0; i < newLoc.length(); i++) {   // 兜底：非 ASCII 字符替换成 ?
      if ((uint8_t)newLoc[i] < 32 || (uint8_t)newLoc[i] > 126) newLoc[i] = '?';
    }
    if (newLoc != weatherLoc) diff = true;
    WeatherDay nwd[3];
    for (int i = 0; i < 3; i++) {
      JsonObject d = days[i].as<JsonObject>();
      const char* dt = d["date"] | "?";
      const char* cd = d["cond"] | "?";
      strncpy(nwd[i].date, dt, 7); nwd[i].date[7] = 0;
      strncpy(nwd[i].cond, cd, 11); nwd[i].cond[11] = 0;
      nwd[i].tmax = atof(d["max"] | "0");
      nwd[i].tmin = atof(d["min"] | "0");
      if (strcmp(nwd[i].date, wd[i].date) != 0 || strcmp(nwd[i].cond, wd[i].cond) != 0 ||
          nwd[i].tmax != wd[i].tmax || nwd[i].tmin != wd[i].tmin) diff = true;
    }
    if (diff) {
      weatherLoc = newLoc;
      for (int i = 0; i < 3; i++) wd[i] = nwd[i];
      weatherChanged = true;
    }
    weatherValid = true;
  } else {
    // 天气缺失（上位机抓取失败/缓存为空）：保留上一次有效天气，不刷成 N/A
    // （从未拿到过天气时 weatherValid 本来为 false，仍显示 N/A）
  }

  Serial.printf("[serial] ok weather=%s\n", weatherValid ? weatherLoc.c_str() : "none");
}

// ---------------- 上位机 WiFi 控制：HTTP 推送 + UDP 发现 ----------------
// 上位机把和串口一样的快照 JSON POST 到 http://<esp-ip>:8080/push；
// 上位机广播 UDP "TS_DISCOVER"（端口 9999）→ 板子回 "TS_HERE <ip>"，自动发现 IP。
ESP8266WebServer httpServer(8080);
WiFiUDP udpDisc;
bool netSrvStarted = false;

void webPushHandler() {
  String body = httpServer.arg("plain");
  if (body.length() == 0) {
    httpServer.send(400, "text/plain", "empty");
    return;
  }
  Serial.printf("[wifi] push %d bytes\n", (int)body.length());
  applyHostJson(body);
  httpServer.send(200, "text/plain", "ok");
}

// 由 readSerial()/loop 驱动：WiFi 连上后启动 HTTP 服务与 UDP 发现
void netService() {
  if (WiFi.status() != WL_CONNECTED) {
    if (netSrvStarted) {              // 断线：停掉 HTTP/UDP，重连后再重新 begin
      httpServer.stop();
      udpDisc.stop();
      netSrvStarted = false;
    }
    return;
  }
  if (!netSrvStarted) {
    httpServer.on("/push", HTTP_POST, webPushHandler);
    httpServer.onNotFound([]() { httpServer.send(404, "text/plain", "not found"); });
    httpServer.begin();
    udpDisc.begin(9999);
    netSrvStarted = true;
    Serial.printf("[wifi] control http://%s:8080/push\n", WiFi.localIP().toString().c_str());
  }
  if (!inHttpClient) httpServer.handleClient();   // 自取请求进行中跳过入站推送（防嵌套分配 OOM）
  int n = udpDisc.parsePacket();
  if (n > 0) {
    char buf[32];
    int len = udpDisc.read(buf, sizeof(buf) - 1);
    if (len > 0) {
      buf[len] = 0;
      if (strncmp(buf, "TS_DISCOVER", 11) == 0) {
        udpDisc.beginPacket(udpDisc.remoteIP(), udpDisc.remotePort());
        udpDisc.print("TS_HERE ");
        udpDisc.print(WiFi.localIP());
        udpDisc.endPacket();
      }
    }
  }
}

String serialLine = "";
void readSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') {
      if (serialLine.length() > 0) {
        applyHostJson(serialLine);
        serialLine = "";
      }
    } else if (c != '\r') {
      serialLine += c;
      if (serialLine.length() > 4096) serialLine = "";
    }
  }
  netService();   // WiFi 控制：HTTP 推送 / UDP 发现（阻塞等待期间也响应）
  uiTick();       // 开机阶段=进度动画；主界面阶段=时钟/滚动/状态栏（阻塞等待中也保持刷新）
}

// ---------------- rendering ----------------
void drawBold(const char* s, int x, int y, uint8_t font) {
  tft.drawString(s, x, y, font);
  tft.drawString(s, x + 1, y, font);
}

// 右侧 80px（x 160..240, y 80..152）：每日余额变动（红涨绿跌）
// 每日变动数字（右 80px）：花几块→到分，几十→到角，几百→到元（均静态居中）；
// 上千 → 在该带内滚动（sprite 掩膜，SansBold18，不带单位）
void drawDeltaNumber() {
  if (!dsValid || !dayBaseValid) return;
  float delta = dsValue - dayBase;
  float ad = delta < 0 ? -delta : delta;
  uint16_t col = TFT_WHITE;
  if (delta > 0.004f) col = TFT_RED;
  else if (delta < -0.004f) col = TFT_GREEN;

  char buf[16];
  if (ad >= 1000.0f) {
    // 上千 → 滚动
    snprintf(buf, sizeof(buf), "%.2f", ad);
    deltaScrollMode = true;
    tft.setFreeFont(&FreeSansBold18pt7b);
    int w = tft.textWidth(buf);
    int unit = w + 24;
    int off = deltaScroll % unit;
    locSpr.fillSprite(TFT_BLACK);
    locSpr.setFreeFont(&FreeSansBold18pt7b);
    locSpr.setTextDatum(TL_DATUM);
    locSpr.setTextColor(col);
    locSpr.drawString(buf, 2 - off, 3);
    locSpr.drawString(buf, 2 - off + unit, 3);
    locSpr.pushSprite(160, 113);
    return;
  }
  deltaScrollMode = false;
  if (ad < 10.0f)       snprintf(buf, sizeof(buf), "%.2f", ad);
  else if (ad < 100.0f) snprintf(buf, sizeof(buf), "%.1f", ad);
  else                  snprintf(buf, sizeof(buf), "%.0f", ad);
  tft.fillRect(160, 113, 80, 36, TFT_BLACK);   // 清掉上次（滚动/更宽数字）的残留（不碰 y=152 分割线）
  tft.setFreeFont(&FreeSansBold18pt7b);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(col, TFT_BLACK);
  tft.drawString(buf, 200, 116);
}

void drawDayDelta() {
  tft.setTextDatum(TC_DATUM);

  // DAY：比 DeepSeek 标题（26px 内置字体）小一号，加粗
  tft.setFreeFont(&FreeSansBold9pt7b);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("DAY", 200, 83);

  if (!dsValid || !dayBaseValid) return;

  float delta = dsValue - dayBase;
  uint16_t col = TFT_WHITE;
  if (delta > 0.004f) col = TFT_RED;
  else if (delta < -0.004f) col = TFT_GREEN;

  int cx = 200;
  if (delta > 0.004f) {
    tft.fillTriangle(cx, 103, cx - 7, 112, cx + 7, 112, col);    // 涨：上三角（缩小）
  } else if (delta < -0.004f) {
    tft.fillTriangle(cx, 112, cx - 7, 103, cx + 7, 103, col);    // 跌：下三角（缩小）
  } else {
    tft.fillRect(cx - 7, 107, 14, 2, TFT_DARKGREY);              // 无变动
  }

  drawDeltaNumber();
}

// 余额数字超宽时：在左 160px 内滚动 "12345.67 CNY"
void drawBalanceScrolling() {
  char buf[32];
  snprintf(buf, sizeof(buf), "%.2f %s", dsValue, dsUnit.c_str());
  tft.setTextDatum(TL_DATUM);
  tft.setTextFont(6);
  tft.setTextColor(TFT_GREEN);            // 透明底（自己负责清区）
  int unit = tft.textWidth(buf, 6) + 40;
  int off = balScroll % unit;
  tft.fillRect(0, 110, 160, 42, TFT_BLACK);          // 110..151：不碰 y=152 分割线 2 和 y=155 斜体标签
  tft.setViewport(0, 110, 160, 42, false);           // 裁剪到左区：右溢部分不再画到 DAY 区
  tft.drawString(buf, 4 - off, 110, 6);
  tft.drawString(buf, 4 - off + unit, 110, 6);
  tft.resetViewport();
}

int labelWidth(const char* txt) {
  if (italicWeather) {
    tft.setFreeFont(&FreeSansBoldOblique12pt7b);
    return tft.textWidth(txt);
  }
  return tft.textWidth(txt, 4);
}

void drawColLabel(int col, const char* txt) {
  tft.setTextDatum(TL_DATUM);   // 静态/滚动都按左上角对齐，否则会沿用上一段的居中基准左移
  int cx = col * 80;
  int w = labelWidth(txt);
  if (w <= 74) {
    if (italicWeather) {
      tft.setFreeFont(&FreeSansBoldOblique12pt7b);
      tft.setTextColor(TFT_WHITE);
      tft.drawString(txt, cx + 3, 155);   // 斜体上移 8px（该字体 ascent 偏大，实际墨迹低 ~5px）
    } else {
      tft.setTextColor(TFT_WHITE);   // 透明背景双画叠加 = 和滚动列一样粗
      drawBold(txt, cx + 4, 161, 4);
    }
    return;
  }
  int unit = w + 30;
  int off = colScroll[col] % unit;
  // 离屏 sprite 做掩膜：超宽标签在 80×36 内无缝滚动，负坐标被 sprite 自动裁剪
  locSpr.fillSprite(TFT_BLACK);
  locSpr.setTextDatum(TL_DATUM);
  locSpr.setTextColor(TFT_WHITE);
  if (italicWeather) {
    locSpr.setFreeFont(&FreeSansBoldOblique12pt7b);
    locSpr.drawString(txt, 4 - off, 4);        // sprite 顶 151 → 墨迹顶 160（比原来高 8px）
    locSpr.drawString(txt, 4 - off + unit, 4);
  } else {
    locSpr.drawString(txt, 4 - off, 10, 4);
    locSpr.drawString(txt, 5 - off, 10, 4);
    locSpr.drawString(txt, 4 - off + unit, 10, 4);
    locSpr.drawString(txt, 5 - off + unit, 10, 4);
  }
  locSpr.pushSprite(cx, 151);
  tft.fillRect(0, 152, 240, 3, TFT_DARKGREY);  // sprite 盖到了分割线 2，补画
}

void drawWeatherLabels() {
  drawColLabel(0, weatherLoc.c_str());
  drawColLabel(1, "Today");
  drawColLabel(2, "Tomorrow");
}

void renderClock() {
  char t[16], d[24];
  if (timeSynced) {
    time_t now = time(nullptr);
    struct tm* tm = localtime(&now);
    strftime(t, sizeof(t), "%H:%M:%S", tm);
    char dt[12];
    strftime(dt, sizeof(dt), "%Y-%m-%d", tm);
    const char* WD[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
    snprintf(d, sizeof(d), "%s %s", dt, WD[tm->tm_wday]);
  } else {
    strcpy(t, "--:--:--");
    strcpy(d, "---- --");
  }

  // 无变化快速返回（loop 现在 10ms 一次，避免反复做无谓测量）
  if (strcmp(t, lastClockStr) == 0 && strcmp(d, lastDateStr) == 0) return;

  // 时间逐位刷新：只重画变化的位
  tft.setTextDatum(TL_DATUM);
  tft.setTextFont(6);
  tft.setTextColor(TFT_WHITE);   // 透明背景：不带黑底，避免盖住上移后的日期
  int x = 4;   // 左对齐：右侧留给状态区（电池 / COM / WiFi）
  bool tail = false;
  for (int i = 0; i < 8; i++) {
    char ch[2] = { t[i], 0 };
    int cw = tft.textWidth(ch, 6);
    if (t[i] != lastClockStr[i]) tail = true;
    if (tail) {
      tft.fillRect(x, 0, cw + 2, 40, TFT_BLACK);   // 清到 40 即可，避免盖到上移后的日期
      tft.drawString(ch, x, 0, 6);
    }
    x += cw;
  }

  // 日期：跨天变化才重画（与时间同中心：时间 x=4..196 → 中心 100；只清日期区，保留右栏图标）
  if (strcmp(d, lastDateStr) != 0) {
    strcpy(lastDateStr, d);
    tft.fillRect(0, 44, 190, 28, TFT_BLACK);
    tft.setTextDatum(MC_DATUM);
    tft.setTextFont(4);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString(d, 100, 58, 4);                // 日期星期上移 6px，靠近时间
    tft.fillRect(0, 72, 240, 3, TFT_DARKGREY);   // 分割线 1（覆盖文字）
  }

  strcpy(lastClockStr, t);
}

// ---------------- 右栏状态区：电池（A0 留接口）+ COM / WiFi 图标 ----------------
// 时间/日期左对齐后，右侧竖排：上=电池百分比，中=COM 图标，下=WiFi 图标（二者可共存）
// ESP8266 有一个 10-bit ADC（NodeMCU 的 A0 引脚，板载分压量程 0~3.2V）。
// 当前未接电池：ADC 采不到数据 → 显示 0%（红）。接电池分压后按实际分压比调整 BAT_DIVIDER。
#define BAT_ENABLED 1
#define BAT_ADC_MV_MAX 3200    // A0 引脚满量程电压（mV）
#define BAT_DIVIDER 2.0f       // 电池电压 / A0 引脚电压（外部分压比）
#define BAT_V_MIN 3.0f         // 0% 对应电压
#define BAT_V_MAX 4.2f         // 100% 对应电压
#define BAT_PRESENT_V 1.5f     // 低于此电压视为未接电池 → 报 0%
bool statComDrawn = false;
bool statWifiDrawn = false;
int statBatPct = -2;           // -2 = 尚未绘制

int readBatteryPct() {
  long sum = 0;
  for (int i = 0; i < 8; i++) sum += analogRead(A0);
  float raw = sum / 8.0f;
  float vbat = raw * (BAT_ADC_MV_MAX / 1023.0f) / 1000.0f * BAT_DIVIDER;
  if (vbat < BAT_PRESENT_V) return 0;   // 未接电池/采不到数据 → 0%
  int pct = (int)((vbat - BAT_V_MIN) / (BAT_V_MAX - BAT_V_MIN) * 100.0f + 0.5f);
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return pct;
}

void drawBatteryPct(int pct) {
  tft.fillRect(198, 0, 42, 20, TFT_BLACK);   // 时钟右端约到 x=196，留 1px 间隙
  if (pct < 0) return;
  char b[12];
  snprintf(b, sizeof(b), "%d%%", pct);
  uint16_t col = TFT_GREEN;
  if (pct <= 10) col = TFT_RED;          // 0-10 红
  else if (pct <= 40) col = TFT_ORANGE;  // 11-40 橙
  tft.setTextDatum(TR_DATUM);
  tft.setTextFont(2);
  tft.setTextColor(col, TFT_BLACK);
  tft.drawString(b, 238, 2, 2);
}

// COM：USB 三叉图标（顶部箭头 + 左圆端 + 右方端）
void drawComIcon(bool on) {
  uint16_t col = on ? TFT_GREEN : TFT_DARKGREY;
  int cx = 218;
  tft.fillRect(204, 21, 28, 21, TFT_BLACK);
  tft.fillTriangle(cx, 24, cx - 3, 29, cx + 3, 29, col);   // 箭头
  tft.fillRect(cx - 1, 29, 2, 12, col);                    // 主干
  tft.fillRect(cx - 8, 32, 8, 2, col);                     // 左支
  tft.fillRect(cx - 9, 28, 2, 6, col);
  tft.fillCircle(cx - 9, 27, 2, col);                      // 圆端
  tft.fillRect(cx, 36, 8, 2, col);                         // 右支
  tft.fillRect(cx + 7, 31, 2, 7, col);
  tft.fillRect(cx + 6, 29, 4, 4, col);                     // 方端
}

void drawWifiIcon(bool on) {
  uint16_t col = on ? TFT_GREEN : TFT_DARKGREY;
  tft.fillRect(204, 48, 28, 17, TFT_BLACK);     // 抬高到日期行：y 48..64
  int cx = 218, cy = 61;                        // 圆点底 = 63，与日期文字墨迹底（字号4 baseline 19）对齐
  for (int k = 1; k <= 2; k++) {
    int r = k * 5;                              // 两条弧：r=5 / 10
    for (int d = -50; d <= 50; d += 2) {        // 以正上方为 0°，±50° 扇形
      float a = (float)d * 0.0174533f;
      int px = cx + (int)lroundf((float)r * sinf(a));
      int py = cy - (int)lroundf((float)r * cosf(a));
      tft.fillRect(px - 1, py - 1, 2, 2, col);
    }
  }
  tft.fillCircle(cx, cy, 2, col);               // 中心点
}

// force=true 用于整屏重画后；否则只在状态变化时重画对应图标
void drawStatusColumn(bool force) {
  bool comOn = hostOnline;
  bool wifiOn = (WiFi.status() == WL_CONNECTED);
  if (force || comOn != statComDrawn) { statComDrawn = comOn; drawComIcon(comOn); }
  if (force || wifiOn != statWifiDrawn) { statWifiDrawn = wifiOn; drawWifiIcon(wifiOn); }
#if BAT_ENABLED
  int pct = readBatteryPct();
#else
  int pct = -1;
#endif
  if (force || pct != statBatPct) { statBatPct = pct; drawBatteryPct(pct); }
}

void renderDeepSeekArea() {
  tft.fillRect(0, 80, 240, 80, TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  if (italicModel) {
    tft.setFreeFont(&FreeSansBoldOblique12pt7b);
    tft.drawString(dsName.c_str(), 4, 76);   // 斜体上移 8px
  } else {
    drawBold(dsName.c_str(), 4, 82, 4);
  }
  if (dsValid) {
    float av = dsValue < 0 ? -dsValue : dsValue;
    char num[16];
    if (av >= 10000.0f) {
      // 几万余额 → 左 160px 内滚动（带单位）
      balScrollMode = true;
      drawBalanceScrolling();
    } else {
      balScrollMode = false;
      // 几十显示到分，几百到角，几千到元（单位始终带上）
      if (av < 100.0f)      snprintf(num, sizeof(num), "%.2f", dsValue);
      else if (av < 1000.0f) snprintf(num, sizeof(num), "%.1f", dsValue);
      else                   snprintf(num, sizeof(num), "%.0f", dsValue);
      tft.setTextColor(TFT_GREEN, TFT_BLACK);
      drawBold(num, 4, 110, 6);
      int w = tft.textWidth(num, 6);
      tft.setTextFont(2);
      tft.setTextColor(TFT_WHITE);   // 透明背景，双画叠加 = 加粗
      int ux = 8 + w;
      for (int i = 0; i < (int)dsUnit.length(); i++) {
        char ch[2] = { dsUnit[i], 0 };
        drawBold(ch, ux, 132, 2);
        ux += tft.textWidth(ch, 2) + 3;   // 字母间距 3px
      }
    }
  } else {
    tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    tft.drawString("N/A", 4, 128, 4);
  }
  drawDayDelta();
  tft.fillRect(0, 152, 240, 3, TFT_DARKGREY);   // 分割线 2（覆盖文字）
}

// 温度着色（取整后与显示一致）：
// >35 红 / 25-35 黄 / 15-24 绿 / 5-14 白 / -5..4 青蓝 / -15..-6 蓝 / < -15 深蓝
uint16_t tempColor(float t) {
  int v = (int)lroundf(t);
  if (v > 35) return TFT_RED;
  if (v >= 25) return TFT_YELLOW;
  if (v >= 15) return TFT_GREEN;
  if (v >= 5) return TFT_WHITE;
  if (v >= -5) return TFT_CYAN;
  if (v >= -15) return 0x03BF;   // 蓝（-15..-6）
  return TFT_BLUE;               // 深蓝（低于 -15）
}

// ---------------- 天气小图标（17x17，绘制中心 (cx,cy)）----------------
void drawWxCloud(int cx, int cy, uint16_t col) {
  tft.fillCircle(cx - 3, cy + 1, 3, col);
  tft.fillCircle(cx + 1, cy - 1, 3, col);
  tft.fillCircle(cx + 4, cy + 1, 2, col);
  tft.fillRect(cx - 5, cy + 1, 11, 3, col);
}

void drawWxFlake(int x, int y, uint16_t col) {
  tft.fillRect(x - 2, y, 5, 1, col);
  tft.fillRect(x, y - 2, 1, 5, col);
}

// 按天气标签画小图标：Sun/Clr/PCld/Cld/Fog/Drzl/Rain/Snow/Shwr/Strm；未知返回 false
bool drawWxIcon(const char* cond, int cx, int cy) {
  const uint16_t RAI = 0x03BF;   // 天蓝（雨滴）
  if (strcmp(cond, "Sun") == 0) {
    tft.fillCircle(cx, cy, 4, TFT_YELLOW);
    tft.fillRect(cx - 8, cy - 1, 2, 2, TFT_YELLOW); tft.fillRect(cx + 7, cy - 1, 2, 2, TFT_YELLOW);
    tft.fillRect(cx - 1, cy - 8, 2, 2, TFT_YELLOW); tft.fillRect(cx - 1, cy + 7, 2, 2, TFT_YELLOW);
    tft.fillRect(cx - 7, cy - 7, 2, 2, TFT_YELLOW); tft.fillRect(cx + 6, cy - 7, 2, 2, TFT_YELLOW);
    tft.fillRect(cx - 7, cy + 6, 2, 2, TFT_YELLOW); tft.fillRect(cx + 6, cy + 6, 2, 2, TFT_YELLOW);
  } else if (strcmp(cond, "Clr") == 0) {
    tft.fillCircle(cx, cy, 4, TFT_YELLOW);
    tft.fillRect(cx - 8, cy - 1, 2, 2, TFT_YELLOW); tft.fillRect(cx + 7, cy - 1, 2, 2, TFT_YELLOW);
    tft.fillRect(cx - 1, cy - 8, 2, 2, TFT_YELLOW); tft.fillRect(cx - 1, cy + 7, 2, 2, TFT_YELLOW);
  } else if (strcmp(cond, "PCld") == 0) {
    tft.fillCircle(cx + 3, cy - 3, 3, TFT_YELLOW);
    tft.fillRect(cx + 3, cy - 8, 2, 1, TFT_YELLOW);
    tft.fillRect(cx + 7, cy - 4, 1, 2, TFT_YELLOW);
    tft.fillRect(cx + 6, cy - 7, 1, 1, TFT_YELLOW);
    drawWxCloud(cx - 1, cy + 2, TFT_LIGHTGREY);
  } else if (strcmp(cond, "Cld") == 0) {
    drawWxCloud(cx, cy, TFT_LIGHTGREY);
  } else if (strcmp(cond, "Fog") == 0) {
    tft.fillRect(cx - 6, cy - 5, 13, 2, TFT_LIGHTGREY);
    tft.fillRect(cx - 8, cy - 1, 17, 2, TFT_LIGHTGREY);
    tft.fillRect(cx - 6, cy + 3, 13, 2, TFT_LIGHTGREY);
  } else if (strcmp(cond, "Drzl") == 0) {
    drawWxCloud(cx, cy - 4, TFT_LIGHTGREY);
    tft.fillRect(cx - 5, cy + 2, 2, 2, RAI);
    tft.fillRect(cx - 1, cy + 5, 2, 2, RAI);
    tft.fillRect(cx + 4, cy + 2, 2, 2, RAI);
  } else if (strcmp(cond, "Rain") == 0) {
    drawWxCloud(cx, cy - 4, TFT_LIGHTGREY);
    tft.drawLine(cx - 4, cy + 1, cx - 6, cy + 6, RAI);
    tft.drawLine(cx, cy + 1, cx - 2, cy + 6, RAI);
    tft.drawLine(cx + 4, cy + 1, cx + 2, cy + 6, RAI);
  } else if (strcmp(cond, "Snow") == 0) {
    drawWxCloud(cx, cy - 4, TFT_LIGHTGREY);
    drawWxFlake(cx - 5, cy + 3, TFT_WHITE);
    drawWxFlake(cx, cy + 6, TFT_WHITE);
    drawWxFlake(cx + 5, cy + 3, TFT_WHITE);
  } else if (strcmp(cond, "Shwr") == 0) {
    tft.fillTriangle(cx, cy - 8, cx - 5, cy + 1, cx + 5, cy + 1, RAI);
    tft.fillCircle(cx, cy + 3, 4, RAI);
  } else if (strcmp(cond, "Strm") == 0) {
    drawWxCloud(cx, cy - 4, TFT_LIGHTGREY);
    tft.drawLine(cx + 2, cy, cx - 2, cy + 3, TFT_YELLOW);
    tft.drawLine(cx + 3, cy, cx - 1, cy + 3, TFT_YELLOW);
    tft.drawLine(cx - 2, cy + 3, cx + 2, cy + 3, TFT_YELLOW);
    tft.drawLine(cx - 1, cy + 3, cx + 3, cy + 3, TFT_YELLOW);
    tft.drawLine(cx + 2, cy + 3, cx - 1, cy + 7, TFT_YELLOW);
    tft.drawLine(cx + 3, cy + 3, cx, cy + 7, TFT_YELLOW);
  } else {
    return false;
  }
  return true;
}

void renderWeatherArea() {
  tft.fillRect(0, 155, 240, 85, TFT_BLACK);   // 155 起：覆盖斜体标签顶部行
  if (weatherValid) {
    drawWeatherLabels();
    tft.setTextDatum(TC_DATUM);
    for (int i = 0; i < 3; i++) {
      int cx = i * 80 + 40;   // 列中心
      // 天气类型 + 右侧小图标（17px），整体居中；未知类型不留图标位
      int cw = tft.textWidth(wd[i].cond, 4);
      bool hasIcon = strcmp(wd[i].cond, "?") != 0;
      int total = hasIcon ? (cw + 1 + 17) : cw;
      int tx0 = cx - total / 2;
      if (tx0 < 0) tx0 = 0;
      tft.setTextDatum(TL_DATUM);
      tft.setTextColor(TFT_WHITE, TFT_BLACK);
      tft.drawString(wd[i].cond, tx0, 187, 4);
      if (hasIcon) drawWxIcon(wd[i].cond, tx0 + cw + 1 + 8, 200);
      // 温度 "最高|最低"：两个数字各自按自身温度着色，中间 2px 白色竖条分隔（比 '/' 窄，-10|-19 也不超 80px）
      char hs[8], ls[8];
      snprintf(hs, sizeof(hs), "%.0f", wd[i].tmax);
      snprintf(ls, sizeof(ls), "%.0f", wd[i].tmin);
      tft.setTextDatum(TL_DATUM);
      int wh = tft.textWidth(hs, 4);
      int wl = tft.textWidth(ls, 4);
      const int gap = 2, barW = 2;
      int x0 = cx - (wh + gap + barW + gap + wl) / 2;
      tft.setTextColor(tempColor(wd[i].tmax), TFT_BLACK);
      tft.drawString(hs, x0, 213, 4);
      tft.fillRect(x0 + wh + gap, 216, barW, 17, TFT_WHITE);
      tft.setTextColor(tempColor(wd[i].tmin), TFT_BLACK);
      tft.drawString(ls, x0 + wh + gap + barW + gap, 213, 4);
    }
  } else {
    tft.setTextFont(2);
    tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    tft.drawString("weather N/A", 4, 200, 2);
  }
}

void renderAll() {
  renderDeepSeekArea();
  renderWeatherArea();
  lastClockStr[0] = 0;
  lastDateStr[0] = 0;
  renderClock();
  drawStatusColumn(true);
}

// 主界面 UI 刷新：时钟（秒）/ 滚动动画 / 区域重绘 / 状态栏。
// 主循环每 10ms 调一次；阻塞等待（HTTP 读循环等）期间由 readSerial() 调用，
// 保证界面秒数和滚动不停，显示沿用断线前最后一次有效的余额/天气。
void uiTick() {
  if (!bootDone) { bootTick(); return; }
  unsigned long now = millis();
  static unsigned long lastUiTickMs = 0;
  if (now - lastUiTickMs < 20) return;   // 节流：避免 HTTP/TLS 读循环里每 ~1ms 空转重测
  lastUiTickMs = now;
  checkDailyBaseReset();
  if (dsChanged) {
    dsChanged = false;
    renderDeepSeekArea();
  }
  if (weatherChanged) {
    weatherChanged = false;
    renderWeatherArea();
  }
  if (dsValid && balScrollMode && now - lastBalScrollMs > 30) {
    lastBalScrollMs = now;
    balScroll += 1;
    drawBalanceScrolling();
  }
  if (dsValid && dayBaseValid && deltaScrollMode && now - lastDeltaScrollMs > 30) {
    lastDeltaScrollMs = now;
    deltaScroll += 1;
    drawDeltaNumber();
  }
  if (weatherValid && now - lastLocScrollMs > 30) {
    lastLocScrollMs = now;
    const char* labels[3] = {weatherLoc.c_str(), "Today", "Tomorrow"};
    for (int c = 0; c < 3; c++) {
      int w = labelWidth(labels[c]);
      if (w > 74) {
        int unit = w + 30;
        colScroll[c] += 1;
        if (colScroll[c] >= unit) colScroll[c] -= unit;   // 无缝循环
        drawColLabel(c, labels[c]);
      }
    }
  }
  // 右栏状态区（COM / WiFi / 电池）：每 500ms 检查一次，状态变化才重画
  static unsigned long lastStatusMs = 0;
  if (now - lastStatusMs > 500) {
    lastStatusMs = now;
    drawStatusColumn(false);
  }
  renderClock();
}

void setup() {
  Serial.begin(115200);
  Serial.setRxBufferSize(1024);
  delay(200);
  setupTimeZone();
  settimeofday_cb(onNtpSynced);

  loadWifiStore();

  tft.init();
  tft.setRotation(0);
  applyDisplayRotation();        // EEPROM 里带上下反转 → 先把方向设成镜像，再画开机屏（只画一遍）
  locSpr.createSprite(80, 36);   // 加高：斜体上移后需要覆盖 151..186 区域
  drawBootScreen();              // 开机进度动画，等首帧数据后切主界面
}

void loop() {
  readSerial();

  unsigned long now = millis();   // 必须在 readSerial 之后取，否则 now < lastHostDataMs 会无符号下溢

  if (hostOnline && now - lastHostDataMs > HOST_TIMEOUT_MS) {
    hostOnline = false;
  }

  // 上位机离线（或开机等待超时）判定
  bool hostSilent = (lastHostDataMs > 0) ? (now - lastHostDataMs > HOST_TIMEOUT_MS)
                                         : (now > (unsigned long)wifiStore.bootWaitSec * 1000UL);

  // 后台非阻塞：WiFi 连接 + NTP。主界面显示后（无论上位机是否在线）都偷偷保持 WiFi 连接；
  // 开机等待超时（ms）时也开始连，边连边动画，不卡界面
  wifiService(now, hostSilent);
  ntpService(now);

  // 上位机离线且 WiFi 已连 → 8266 自取余额 / 天气（限频；失败保留断线前最后一次有效值）
  // 开机阶段若 NTP 刚发起且未完成，先等它结束（最多 8s 超时），避免跳过进度条里程碑 2
  if (!hostOnline && hostSilent && WiFi.status() == WL_CONNECTED && (bootDone || timeSynced || !ntpPending)) {
    unsigned long dsIv = (unsigned long)wifiStore.refreshSec * 1000UL;
    if (lastSelfFetchMs == 0 || now - lastSelfFetchMs >= dsIv) {
      bool okds = fetchDeepSeekSelf();
      lastSelfFetchMs = okds ? now : (now - dsIv + 60000UL);  // 失败 60s 后重试
    }
    if (lastWeatherSelfMs == 0 || now - lastWeatherSelfMs >= WEATHER_SELF_INTERVAL_MS) {
      bool okwx = fetchWeatherSelf();
      lastWeatherSelfMs = okwx ? now : (now - WEATHER_SELF_INTERVAL_MS + 60000UL);
    }
  }

  // 开机进度阶段：首帧数据到达才切到主界面
  if (!bootDone) {
    if (dsChanged || weatherChanged || dsValid || weatherValid) {
      bootProgress(BOOT_SEGS);
      delay(250);                 // 让满格进度条停留一下再切主界面
      bootDone = true;
      dsChanged = false;
      weatherChanged = false;
      tft.fillScreen(TFT_BLACK);
      lastClockStr[0] = 0;
      lastDateStr[0] = 0;
      renderAll();
    } else {
      bootTick();
      delay(10);
      return;
    }
  }

  uiTick();
  delay(10);
}
