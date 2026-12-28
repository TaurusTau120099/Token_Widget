#pragma once

// 复制本文件为 config.h 并填入你自己的值。
// config.h 已被 .gitignore 忽略，不会提交到仓库。

// ---- WiFi ----
const char* WIFI_SSIDS[] = {"WIFI_1", "WIFI_2", "WIFI_3"};
const char* WIFI_PASS = "your_password";

// ---- DeepSeek ----
const char* DEEPSEEK_API_KEY = "sk-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx";

// ---- 8266 自行联网（上位机关闭时）----
// 天气城市（英文，如 "Shanghai" / "Xi'an"）；留空 = 用 IP 定位
const char* SELF_CITY = "Shanghai";
