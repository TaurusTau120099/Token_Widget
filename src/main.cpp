#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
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

const unsigned long HOST_TIMEOUT_MS       = 120UL * 1000UL;
const unsigned long WIFI_RETRY_MS         = 30UL * 1000UL;
const unsigned long WEATHER_SELF_INTERVAL_MS = 4UL * 3600UL * 1000UL;
unsigned long lastWeatherSelfMs = 0;

// ---- 开机进度动画 ----
bool bootDone = false;
char bootStatus[40] = "waiting host...";

// ---- 8266 自联网 WiFi 凭据（上位机下发 → 存 EEPROM，持久化）----
#define WIFI_STORE_MAGIC 0x54574D33UL
#define WIFI_MAX 5
struct WifiEntry { char ssid[33]; char pass[65]; };
struct WifiStore {
  uint32_t magic;
  uint8_t count;
  uint8_t bootWaitSec;   // 0-60；0 = 不等上位机直接连 WiFi
  uint16_t refreshSec;   // 60-43200
  WifiEntry list[WIFI_MAX];
  char apiKey[80];       // 上位机下发的 API Key（自取用；空=回退 config.h）
  char apiBase[72];      // 订阅网址（如 https://api.deepseek.com；空=官方）
  char selfCity[24];     // 自取天气英文城市（空=回退 config.h SELF_CITY）
};
WifiStore wifiStore;
bool wifiStoreValid = false;

void setBootStatus(const char* s) {
  strncpy(bootStatus, s, sizeof(bootStatus) - 1);
  bootStatus[sizeof(bootStatus) - 1] = 0;
  if (!bootDone) {
    tft.fillRect(0, 166, 240, 28, TFT_BLACK);
    tft.setTextDatum(MC_DATUM);
    tft.setTextFont(2);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString(bootStatus, 120, 180, 2);
  }
}

void drawBootScreen() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(MC_DATUM);
  tft.setTextFont(4);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Token Share", 120, 70, 4);
  tft.setTextFont(2);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString("Desktop Widget", 120, 98, 2);
  tft.drawRect(40, 138, 160, 14, TFT_WHITE);
  setBootStatus(bootStatus);
}

void animateBoot() {
  static unsigned long lastT = 0;
  static int bx = 0;
  unsigned long now = millis();
  if (now - lastT < 24) return;
  lastT = now;
  bx += 2;
  if (bx > 156) {
    bx = 0;
    tft.fillRect(42, 140, 156, 10, TFT_BLACK);
  } else {
    tft.fillRect(42, 140, bx, 10, TFT_GREEN);
  }
}

void loadWifiStore() {
  EEPROM.begin(1024);
  EEPROM.get(0, wifiStore);
  for (int i = 0; i < WIFI_MAX; i++) {
    wifiStore.list[i].ssid[32] = 0;
    wifiStore.list[i].pass[64] = 0;
  }
  wifiStore.apiKey[79] = 0;
  wifiStore.apiBase[71] = 0;
  wifiStore.selfCity[23] = 0;
  if (wifiStore.magic == WIFI_STORE_MAGIC) {
    wifiStoreValid = true;
    if (wifiStore.count > WIFI_MAX) wifiStore.count = 0;
    if (wifiStore.bootWaitSec > 60) wifiStore.bootWaitSec = 20;
    if (wifiStore.refreshSec < 60 || wifiStore.refreshSec > 43200) wifiStore.refreshSec = 180;
  } else {
    wifiStoreValid = false;
    memset(&wifiStore, 0, sizeof(wifiStore));
    wifiStore.bootWaitSec = 20;
    wifiStore.refreshSec = 180;
  }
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

bool tryWiFi(const char* ssid, const char* pass) {
  char st[40];
  snprintf(st, sizeof(st), "WiFi: %s", ssid);
  setBootStatus(st);
  Serial.printf("Trying WiFi [%s] ...\n", ssid);
  WiFi.begin(ssid, pass);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
    readSerial();
    if (hostOnline) { WiFi.disconnect(); return false; }   // 上位机恢复 → 放弃 WiFi
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("Connected -> %s\n", WiFi.localIP().toString().c_str());
    return true;
  }
  WiFi.disconnect();
  delay(300);
  return false;
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
  // 上位机下发的 WiFi 列表（EEPROM，按优先级）优先；失败再试 config.h 里的
  if (wifiStoreValid) {
    for (int i = 0; i < wifiStore.count && i < WIFI_MAX; i++) {
      if (hostOnline) return;
      if (wifiStore.list[i].ssid[0] && tryWiFi(wifiStore.list[i].ssid, wifiStore.list[i].pass)) return;
    }
  }
  int n = sizeof(WIFI_SSIDS) / sizeof(WIFI_SSIDS[0]);
  for (int i = 0; i < n; i++) {
    if (hostOnline) return;
    if (tryWiFi(WIFI_SSIDS[i], WIFI_PASS)) return;
  }
}

void syncTimeNTP() {
  setBootStatus("NTP sync...");
  configTime(8 * 3600, 0, "ntp.aliyun.com", "pool.ntp.org", "time.nist.gov");
  unsigned long start = millis();
  while (millis() - start < 5000) {
    readSerial();
    if (hostOnline) return;
    if (time(nullptr) > 1600000000) {
      timeSynced = true;
      time_t t = time(nullptr);
      struct tm* tm = localtime(&t);
      lastSyncDay = tm->tm_yday;
      return;
    }
    delay(250);
  }
  timeSynced = (time(nullptr) > 1600000000);
}

bool fetchDeepSeekSelf() {
  setBootStatus("loading data...");
  // 自取用 API 地址/Key：优先上位机下发（EEPROM），空则回退 config.h
  const char* base = wifiStore.apiBase[0] ? wifiStore.apiBase : "https://api.deepseek.com";
  const char* key = wifiStore.apiKey[0] ? wifiStore.apiKey : DEEPSEEK_API_KEY;
  const char* hs = base;
  if (strncmp(hs, "https://", 8) == 0) hs += 8;
  else if (strncmp(hs, "http://", 7) == 0) hs += 7;
  char host[80];
  size_t hostLen = strcspn(hs, "/");
  if (hostLen > sizeof(host) - 1) hostLen = sizeof(host) - 1;
  memcpy(host, hs, hostLen);
  host[hostLen] = 0;
  const char* basePath = hs + hostLen;

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(12000);
  client.setBufferSizes(512, 512);
  if (!client.connect(host, 443)) return false;   // 失败保留上次有效值，不抹成 N/A

  String path = String(basePath) + "/user/balance";
  client.print("GET ");
  client.print(path);
  client.print(" HTTP/1.0\r\n");
  client.printf("Host: %s\r\n", host);
  client.print("User-Agent: ESP8266\r\n");
  client.printf("Authorization: Bearer %s\r\n", key);
  client.print("Accept: application/json\r\nConnection: close\r\n\r\n");

  String body = "";
  bool bodyStarted = false;
  int status = 0;
  unsigned long t0 = millis();
  while (client.connected() || client.available()) {
    readSerial();
    if (hostOnline) { client.stop(); return false; }   // 上位机恢复 → 放弃自取
    if (millis() - t0 > 15000UL) break;                // 总超时
    if (client.available()) {
      String line = client.readStringUntil('\n');
      line.trim();
      if (!bodyStarted) {
        if (line.startsWith("HTTP/")) status = line.substring(9, 12).toInt();
        else if (line.length() == 0) bodyStarted = true;
      } else body += line;
    } else {
      delay(1);   // 无数据让出 CPU
    }
  }
  client.stop();
  if (status != 200) return false;

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) return false;
  JsonArray infos = doc["balance_infos"].as<JsonArray>();
  if (infos.isNull() || infos.size() == 0) return false;
  JsonObject first = infos[0].as<JsonObject>();
  String amt = first["total_balance"] | "0";
  dsUnit = first["currency"] | "CNY";
  dsValue = atof(amt.c_str());
  dsValid = true;
  dsChanged = true;
  ensureDayBase();
  Serial.printf("[self] DeepSeek %s %s\n", amt.c_str(), dsUnit.c_str());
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

template <typename ClientT>
bool httpGetVia(ClientT& c, const char* host, uint16_t port, const String& path, String& body) {
  if (!c.connect(host, port)) return false;
  c.print("GET ");
  c.print(path);
  c.print(" HTTP/1.0\r\n");   // 1.0：避免服务器用 chunked 编码（我们的极简读取器不解析 chunk）
  c.printf("Host: %s\r\n", host);
  c.print("User-Agent: ESP8266\r\nAccept: application/json\r\nConnection: close\r\n\r\n");
  body = "";
  bool bodyStarted = false;
  int status = 0;
  unsigned long t0 = millis();
  while (c.connected() || c.available()) {
    readSerial();
    if (hostOnline) { c.stop(); return false; }   // 上位机恢复 → 放弃自取
    if (millis() - t0 > 15000UL) break;           // 总超时
    if (c.available()) {
      String line = c.readStringUntil('\n');
      line.trim();
      if (!bodyStarted) {
        if (line.startsWith("HTTP/")) status = line.substring(9, 12).toInt();
        else if (line.length() == 0) bodyStarted = true;
      } else body += line;
    } else {
      delay(1);
    }
  }
  c.stop();
  return status == 200;
}

bool httpsGetSelf(const char* host, const String& path, String& body) {
  WiFiClientSecure c;
  c.setInsecure();
  c.setTimeout(12000);
  c.setBufferSizes(512, 512);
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
    if (!httpsGetSelf("geocoding-api.open-meteo.com", path, body)) {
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
  if (!httpsGetSelf("api.open-meteo.com", path, body)) {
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
      if (strcmp(sk, wifiStore.apiKey) != 0) { strncpy(wifiStore.apiKey, sk, 79); wifiStore.apiKey[79] = 0; changed = true; }
      if (strcmp(sb, wifiStore.apiBase) != 0) { strncpy(wifiStore.apiBase, sb, 71); wifiStore.apiBase[71] = 0; changed = true; }
      if (strcmp(sc, wifiStore.selfCity) != 0) { strncpy(wifiStore.selfCity, sc, 23); wifiStore.selfCity[23] = 0; changed = true; }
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
    if (weatherValid) weatherChanged = true;   // 有效→无效也要触发重绘（显示 N/A）
    weatherValid = false;
  }

  Serial.printf("[serial] ok weather=%s\n", weatherValid ? weatherLoc.c_str() : "none");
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
  tft.fillRect(0, 110, 160, 48, TFT_BLACK);
  tft.setViewport(0, 110, 160, 48, false);  // 裁剪到左区：右溢部分不再画到 DAY 区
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
  int totalW = tft.textWidth(t, 6);
  int x = 120 - totalW / 2;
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

  // 日期：跨天变化才重画
  if (strcmp(d, lastDateStr) != 0) {
    strcpy(lastDateStr, d);
    tft.fillRect(0, 44, 240, 28, TFT_BLACK);
    tft.setTextDatum(MC_DATUM);
    tft.setTextFont(4);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString(d, 120, 58, 4);                // 日期星期上移 6px，靠近时间
    tft.fillRect(0, 72, 240, 3, TFT_DARKGREY);   // 分割线 1（覆盖文字）
  }

  strcpy(lastClockStr, t);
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

void renderWeatherArea() {
  tft.fillRect(0, 155, 240, 85, TFT_BLACK);   // 155 起：覆盖斜体标签顶部行
  if (weatherValid) {
    drawWeatherLabels();
    tft.setTextDatum(TC_DATUM);
    for (int i = 0; i < 3; i++) {
      int cx = i * 80 + 40;   // 列中心
      tft.setTextColor(TFT_YELLOW, TFT_BLACK);
      tft.drawString(wd[i].cond, cx, 187, 4);
      char tmp[16];
      snprintf(tmp, sizeof(tmp), "%.0f/%.0f", wd[i].tmax, wd[i].tmin);
      tft.setTextColor(TFT_CYAN, TFT_BLACK);
      tft.drawString(tmp, cx, 213, 4);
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
}

void setup() {
  Serial.begin(115200);
  Serial.setRxBufferSize(1024);
  delay(200);
  setupTimeZone();

  loadWifiStore();

  tft.init();
  tft.setRotation(0);
  locSpr.createSprite(80, 36);   // 加高：斜体上移后需要覆盖 151..186 区域
  drawBootScreen();              // 开机进度动画，等首帧数据后切主界面
}

void loop() {
  readSerial();

  unsigned long now = millis();   // 必须在 readSerial 之后取，否则 now < lastHostDataMs 会无符号下溢

  if (hostOnline && now - lastHostDataMs > HOST_TIMEOUT_MS) {
    hostOnline = false;
  }

  // 上位机离线（或开机 20s 无数据）→ 8266 自行连 WiFi 取余额 + 天气（限频，避免连续 HTTPS 阻塞界面）
  bool hostSilent = (lastHostDataMs > 0) ? (now - lastHostDataMs > HOST_TIMEOUT_MS)
                                         : (now > (unsigned long)wifiStore.bootWaitSec * 1000UL);
  if (!hostOnline && hostSilent) {
    if (WiFi.status() != WL_CONNECTED) {
      if (lastWifiTryMs == 0 || now - lastWifiTryMs > WIFI_RETRY_MS) {
        lastWifiTryMs = now;
        connectWiFi();
      }
    } else {
      if (!timeSynced) syncTimeNTP();
      // 自行联网模式下每天 0 点 NTP 重对齐
      time_t tt = time(nullptr);
      if (tt > 1600000000) {
        struct tm* tm = localtime(&tt);
        if (tm->tm_hour == 0 && tm->tm_yday != lastSyncDay) syncTimeNTP();
      }
      unsigned long dsIv = (unsigned long)wifiStore.refreshSec * 1000UL;
      if (!hostOnline && (lastSelfFetchMs == 0 || now - lastSelfFetchMs >= dsIv)) {
        bool okds = fetchDeepSeekSelf();
        lastSelfFetchMs = okds ? now : (now - dsIv + 60000UL);  // 失败 60s 后重试
      }
      if (!hostOnline && (lastWeatherSelfMs == 0 || now - lastWeatherSelfMs >= WEATHER_SELF_INTERVAL_MS)) {
        bool okwx = fetchWeatherSelf();
        lastWeatherSelfMs = okwx ? now : (now - WEATHER_SELF_INTERVAL_MS + 60000UL);
      }
    }
  }

  // 开机进度动画阶段：首帧数据到达才切到主界面
  if (!bootDone) {
    if (dsChanged || weatherChanged || dsValid || weatherValid) {
      bootDone = true;
      dsChanged = false;
      weatherChanged = false;
      tft.fillScreen(TFT_BLACK);
      lastClockStr[0] = 0;
      lastDateStr[0] = 0;
      renderAll();
    } else {
      animateBoot();
      delay(10);
      return;
    }
  }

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

  renderClock();
  delay(10);
}
