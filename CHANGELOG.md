# Changelog

## v0.1.2

### 界面 / 交互
- 时间左对齐；日期星期与时间同中心；右栏竖排：上=电池 %（0-10 红 / 11-40 橙 / 41-100 绿；
  A0 ADC 未接电池采不到数据时显示 0%）、中=USB 三叉 COM 图标、下=WiFi 图标（抬到与日期行同高，底部对齐）
- 开机界面：标题/副标题换 FreeSansBold 18pt / 12pt 放大加粗；进度条改为 5 段
  （WiFi 已连 / NTP 已校时 / 余额已取 / 天气已取 / 全部完成），当前段内扫描动画，阻塞等待期间也在动；
  满格后停留 250ms 再切主界面
- 城市搜索：Open-Meteo 地理编码查不到的中文小城市（如 辽宁抚顺）自动回退 OSM Nominatim；
  选中后 city_id 存 `osm:<lat>,<lon>|<英文短名>`（离线解析不查网络；英文短名可被 Open-Meteo 搜到，
  8266 脱机自取天气也能用）

### 修复（第二轮审计）
- GUI：重启后再保存不再清空 `city_id`（启动时按现有配置恢复 `city_pick`）；串口下拉每次展开重新扫描（postcommand）
- 固件：脱机自取按供应商下发 `self.kind` 走对应接口与解析（Moonshot / SiliconFlow / OpenRouter），
  订阅网址解析 http/https 与自定义端口；API Key 上限 80→128、订阅网址 72→96（WifiStore v4）
- 固件：余额滚动视口/清屏高度 48→42（不再盖住分割线 2 与斜体标签顶部）；DAY 变动数字静态绘制前清区（防残留）
- 固件：每日 0 点 NTP 重对齐真正等待同步（`settimeofday_cb` 回调标记，不再立刻误判已返回）；新增 `[ntp] synced` 日志
- 上位机：IP 定位强制直连（不走代理）；串口先设 DTR/RTS 再 `open()`（避免打开瞬间默认电平复位板子）；头部注释同步

### 新增
- 时间/日期栏左对齐（字体不变）；右侧状态区竖排：上=电池电量百分比（A0 ADC 留接口，`BAT_ENABLED` 默认 0），
  中=COM 图标，下=WiFi 图标（绿=活跃 / 灰=未连接，可共存）

### 修复（代码审计整改）
- 固件：自取余额请求改 HTTP/1.0（与天气路径一致）；两个 HTTP(S) 读循环加 15s 总超时 + 空闲 yield
- 固件：脱机联网/校时等阻塞等待期间穿插读串口，上位机恢复立即放弃回退
- 固件：上位机下发的 API Key / 订阅网址 / 英文城市 随快照下发并存 EEPROM（WifiStore v3），
  8266 脱机自取优先使用（空则回退 config.h）；EEPROM 扩容到 1024B
- 固件：余额滚动改视口裁剪，消除每帧清重画 DAY 区的闪烁；天气区清屏起点 160→155（修斜体标签残影）
- 上位机：`_provider_kind` 按 URL/域名/provider 名识别供应商（moonshot.ai 可用，增 Moonshot 国际预设）；
  城市选择保存 city_id 精确锁定（同名城市不再选错）；串口打开后 DTR/RTS 拉低；日志限行 800；
  字节数日志修正；去掉重复 load_config；test_usage.py 删除、test_serial.py 更新；
  config.example.json/README 同步新字段

### 新增
- 上位机界面双列布局重构（920×680）：左列 模型与账号 / 串口连接 / 显示与系统，右列 8266 自联网设置 / 运行日志
- 「模型与账号」新增「供应商」下拉（DeepSeek 官方 / Moonshot(Kimi) / SiliconFlow 国际 / OpenRouter / 自定义）
  选供应商自动填入「订阅网址」（仍可手动编辑；自定义网址按 DeepSeek 兼容 /user/balance 解析）
- server.py 按供应商解析余额：deepseek(/user/balance) / moonshot(/v1/users/me/balance) /
  siliconflow(/v1/user/info) / openrouter(/v1/credits)；新增 provider / api_base 配置
- 上位机 GUI 新增「8266 自联网设置」卡片：5 个按优先级的 WiFi（SSID+密码，可显示密码）、
  开机等待上位机时间（0-60 秒，0=不等直接连 WiFi）、刷新频率（60-43200 秒，默认 180=3 分钟）；
  随快照 JSON 经串口下发，8266 存入 EEPROM（断电不丢）
- 8266 自行联网：按优先级依次尝试 5 个 WiFi（失败回落 config.h 的 WIFI_SSIDS）；
  余额自取间隔 = 刷新频率；开机等待时间到时即连 WiFi（不再被 30s 重试门限拖延）
- 上位机 DeepSeek 数据缓存 TTL 跟随「刷新频率」设置（天气仍 4 小时）
- 开机进度动画：Token Share 标题 + 进度条 + 状态文字（waiting host… → WiFi: <ssid> →
  NTP sync… → loading data… / loading weather…），首帧数据到达后切入主界面

## v0.1.1c

### 新增：关闭上位机也能显示全部信息（8266 自行联网）
- 上位机 120 秒无数据（或开机 20 秒仍无上位机）→ 8266 自动连 WiFi 自行获取：
  - DeepSeek 余额（每 5 分钟；失败 60 秒后重试）
  - 三天天气预报（每 4 小时；失败 60 秒后重试）：Open-Meteo，城市用 config.h 的 `SELF_CITY`（英文），留空则 IP 定位
  - NTP 时钟校时（开机 + 每天 0 点重对齐）
- `include/config.h` / `config.example.h` 新增 `SELF_CITY`
- 修复：自取数据的 HTTP 请求改用 HTTP/1.0，避免服务器 chunked 编码导致 JSON 解析失败

## v0.1.0c

### 修复 / 加固
- 固件：天气任意字段（地址/日期/天气类型/温度）变化都会刷新；原先只比较首日日期，同一天内的预报更新不刷新
- 固件：天气数据变无效时立即重绘为 N/A（原先不会触发）
- 固件：WiFi 自查失败时保留上次有效余额（原先失败会把屏幕余额抹成 N/A）
- 固件：每日基准重置检查节流到 1 秒（loop 降到 10ms 后避免高频 localtime）
- 上位机：抓取失败保留旧数据并 30 秒后重试；原先失败结果会被当成功缓存满 TTL（余额 5 分钟 / 天气 4 小时都变空）
- 上位机：网络请求超时 20s→10s、重试 3→2，网络故障时不再长时间阻塞串口推送
- GUI：模型名称只允许 ASCII 字符（屏幕字库限制）、长度 ≤12；波特率范围 300~2000000 校验
- GUI：城市搜索改为线程安全队列投递（原先子线程直接调 root.after 不安全）
- GUI：config.json 缺失/损坏时弹窗提示（原先 pythonw 下静默退出）

### 功能（自初始版本累计）
- ESP8266 + ST7789 240×240 固件：时间/日期星期（逐位刷新）、DeepSeek 余额、每日余额变动（红涨绿跌）、三天天气
- 余额/变动按量级自适应小数位：几十→到分、几百→到角、几千→到元；余额上万、变动上千自动滚动
- 天气列标签 sprite 掩膜无缝滚动（地址 / Today / Tomorrow）；中文城市搜索、屏幕显示英文地名（如 西安 → Xi'an）
- 模型名称 / 天气部分斜体显示（GUI 独立开关）
- 上位机 tkinter GUI：配置/城市搜索/开机自启/实时日志；server.py 命令行版可无窗口运行
- 8266 与上位机串口断开时自动回退 WiFi 自查 DeepSeek（限频 5 分钟）
