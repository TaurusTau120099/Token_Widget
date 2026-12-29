# Desktop Token Share

ESP8266 + ST7789 240×240 桌面小摆件：显示 DeepSeek 余额、每日余额变动、时间日期、三天天气预报。

```
┌─────────────────────────┐
│ 14:23:05          0%    │  ← 时间左对齐；右上：电池 %（0-10 红 / 11-40 橙 / 41-100 绿）
│                 [USB]   │  ← 中：USB 三叉 COM 图标（上位机串口在线）
│   2026-12-28 SAT  ((•)) │  ← 日期与时间同中心；右下（与日期底部同高）：WiFi 图标
├─────────────────────────┤
│ DeepSeek     DAY        │  ← 模型名（可切斜体）
│ 51.20 CNY    ▲ 5.24     │  ← 余额（按量级自适应精度）+ 每日变动（红涨绿跌）
├─────────────────────────┤
│ Shanghai   Today  Tomor…│  ← 天气三列（过宽自动滚动，sprite 掩膜）
│ Sun☀     Clr☀    Cld☁  │  ← 天气类型（白色）+ 自绘小图标，整体居中
│ 4│-3    9│-1    10│0    │  ← 最高|最低（各自按自身温度着色：>35 红 / 25-35 黄 / 15-24 绿 / 5-14 白 / -5..4 青蓝 / -15..-6 蓝 / <-15 深蓝）
└─────────────────────────┘
```

## 架构

```
PC 上位机 (python host/gui.py)
   ├─ 拉取 DeepSeek 余额（每 refresh_sec，默认 180 秒=3 分钟；api.deepseek.com/user/balance）
   ├─ 拉取 Open-Meteo 三天天气（每 4 小时，免费无 key；支持中文城市搜索）
   └─ 每 10 秒把 JSON 推给 ESP8266（串口 COM10 或 WiFi HTTP POST）

ESP8266 (src/main.cpp)
   ├─ 解析串口 JSON → 刷新屏幕（分区域刷新，无整屏闪烁）；上位机优先（串口快）
   ├─ 主界面显示后在后台非阻塞连 WiFi / 保持连接（不等上位机掉线），掉线即秒切自取
   ├─ 时钟：开机对齐 + 每天 0 点对齐（非阻塞 NTP）；每日变动基准：每天凌晨 2 点重置
   └─ 上位机断开时：WiFi 自行取 DeepSeek + 天气（参数来自 EEPROM / 快照下发）；
      重连/等待期间界面照常走秒和滚动，数据沿用断线前最后一次有效值
```

## 硬件

| 屏幕引脚 | NodeMCU (ESP-12F 28 脚) | GPIO | 说明 |
|---|---|---|---|
| VCC | 3V3 | — | 3.3V 供电 |
| GND | GND | — | 共地 |
| SCL / SCK | D5 | GPIO14 | SPI 时钟 |
| SDA / MOSI | D7 | GPIO13 | SPI 数据 |
| CS | 不接 | — | 该屏无片选，模块内部常选 |
| DC / RS | D3 | GPIO0 | 数据/命令 |
| RES / RST | D4 | GPIO2 | 复位 |
| BLK / LED | 3V3 | — | 背光（高电平点亮） |

## 快速开始

### 1. 固件（PlatformIO）

```bash
cp include/config.example.h include/config.h      # 填 WiFi 名称/密码、DeepSeek API Key、SELF_CITY（英文城市）
pio run -t upload                                  # 烧录（upload_port 在 platformio.ini，默认 COM10）
```

### 2. 上位机

```bash
pip install pyserial                 # 唯一需要装的三方库；其余全部标准库
python host/gui.py                   # 或双击 start_host.bat
```

首次使用在界面里填 DeepSeek API Key，城市可用「搜索」下拉框选（中英文均可）。
配置改动自动保存并应用（点击别处/回车立即生效，停 10 秒自动生效；也可点「保存并应用」或 Ctrl+S）。
界面里的「开机自启」会写注册表 Run 键。
「串口连接」卡片的「推送方式」开关可切 COM 串口 / WiFi（ESP IP 留空自动 UDP 发现），
以及「下载程序到 8266（首次/升级）」按钮（内部调 `pio run -t upload`，板子需用 USB 连着）。

`host/config.json` 字段：`serial_port`、`baud`、`deepseek_key`、
`provider`（供应商名）、`api_base`（订阅网址/API base）、`city`/`city_id`（城市，id 为地理编码精确 id）、
`model`（屏幕上显示的名称）、`italic_model`、`italic_weather`、
`flip_vertical`（上下反转，分光棱镜用：整屏上下镜像）、
`wifi_list`（上位机下发的 8266 自联网 WiFi 列表，最多 5 个按优先级）、
`boot_wait_sec`（开机等待上位机秒数 0-60）、`refresh_sec`（余额刷新频率秒 60-43200）、
`wifi_control`（true=上位机经 WiFi 推送而非串口）、`esp_ip`（8266 的 IP，留空自动 UDP 发现）。

## 功能细节

- **余额精度自适应**：几十→到分(51.20)，几百→到角(512.3)，几千→到元(5123)，
  几万→滚动显示（始终带 CNY）；每日变动同理：几块→到分，几十→到角，几百→到元，上千→滚动（不带单位）
- **每日变动**：红涨绿跌三角箭头；基准每天凌晨 2 点重置，开机不足 24 小时按开机值算
- **天气**：昨天/今天/明天三列；地址按中文搜索（Open-Meteo 地理编码查不到的小城市如 辽宁抚顺
  自动回退 OSM Nominatim，选中后 `city_id` 存 `osm:<lat>,<lon>|<英文短名>`，离线可用），
  屏幕显示英文地名（固件字库仅 ASCII，西安 → Xi'an）；过宽标签（如 Tomorrow、长地名）用离屏 sprite 掩膜无缝滚动
- **右上状态区**：时间左对齐、日期星期与时间同中心，右侧竖排 —— 上=电池百分比
  （ESP8266 的 A0 是 10-bit ADC；未接电池采不到数据时显示 0%；0-10 红 / 11-40 橙 / 41-100 绿；
  接 1S 电池分压后按实际分压比调 `BAT_DIVIDER`）、中=USB 三叉 COM 图标（上位机串口在线）、
  下=WiFi 图标（抬高到与日期行同高；8266 已连 WiFi）；绿色=活跃、灰色=离线，二者可同时亮
- **开机界面**：FreeSansBold 大标题/副标题 + 连续进度条（5 个阶段：WiFi 已连 / NTP 已校时 / 余额已取 /
  天气已取 / 全部完成，完成阶段直接涂绿、无分段线；当前段按阶段时长渐满，单调不回绕）、
  状态文字 12pt 常规体（与 Desktop Widget 同字号、不加粗，含 `WiFi: <ssid>` 行）、
  底部黑底白字斜体 Powered by S&Ss
  （字形上叠同角度 45° 红蓝条纹，sprite 遮罩；第一条约在 36% 处，高斯密度向右递增，右侧红底 + 蓝线（3..6px）），首帧数据到达后切主界面
- **斜体开关**：模型名 / 天气部分可独立在 GUI 里切换斜体显示
- **防卡死**：串口数据丢失才回退 WiFi 自查，且限频；主循环 10ms，滚动 1px/30ms
- **上位机关闭也能用**：8266 自行连 WiFi 拉取余额 + Open-Meteo 三天天气 + NTP 校时
  （优先使用上位机下发的 API Key / 订阅网址 / 供应商类型 / 英文城市（存 EEPROM），空则回退 `config.h`；
  脱机自取按供应商走对应接口：deepseek `/user/balance`、moonshot `/v1/users/me/balance`、
  siliconflow `/v1/user/info`、openrouter `/v1/credits`；订阅网址支持 http/https 与自定义端口；
  上位机恢复后自动切回串口数据）
- **NTP**：开机 + 每天 0 点重对齐，等待 SNTP 回调确认（`settimeofday_cb`）

## 目录结构

```
├── platformio.ini           # ESP8266 + TFT_eSPI（ST7789 240x240）构建配置
├── src/main.cpp             # 固件全部逻辑
├── include/
│   ├── config.example.h     # WiFi / API Key 模板
│   └── config.h             # （gitignore）真实凭据
├── host/
│   ├── gui.py               # tkinter 图形界面上位机（主入口）
│   ├── server.py            # 无窗口命令行版（抓取 + 推送：串口 / WiFi）
│   ├── config.example.json  # 配置模板
│   ├── test_serial.py
├── scripts/                 # 调试用：串口抓包、GUI 截图、DTR/RTS 测试
└── start_host.bat           # 双击启动 GUI
```

## 已知说明

- 8266 无硬件浮点，绘制文字/图形避免抗锯齿类慢路径（drawWideLine 等）
- 屏幕字库只有 ASCII（内置字体 + FreeSans FreeFont），所以天气地址显示英文地名
- ChatGPT/Gemini 额度显示曾实现过，因需要 VPN/官方无额度接口等原因已移除
- 固件 HTTPS 使用 `setInsecure()`（不校验证书，ESP8266 常见折中，存在中间人风险，仅个人局域网内使用）
