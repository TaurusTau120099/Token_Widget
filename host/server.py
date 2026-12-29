#!/usr/bin/env python3
"""PC host bridge ("上位机") for the ESP8266 desk-widget — SERIAL mode.

Fetches DeepSeek balance and 3-day weather (yesterday / today / tomorrow) and
pushes the combined JSON to the ESP8266 over serial (COM10) every 10s.

Fetch schedule (to reduce network overhead):
  - DeepSeek: cached, refreshed every refresh_sec (default 180s).
  - Weather:  cached, refreshed every 4 hours.
  - The pushed `ts` is fresh each cycle (used by the ESP8266 for its
    once-a-day midnight clock alignment).

Weather uses Open-Meteo (free, no key). Location comes from the "city" config
if set (geocoded), otherwise from IP geolocation (direct connection so the VPN
proxy does not skew it).

Python 3 stdlib + pyserial. Run directly:  python server.py
"""

import json
import os
import time
import urllib.request
import urllib.parse

try:
    import serial
except ImportError:
    serial = None

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
CONFIG_PATH = os.path.join(BASE_DIR, "config.json")

REFRESH_INTERVAL = 10          # push interval (seconds)
WEATHER_TTL = 4 * 3600         # 4 hours
REQUEST_TIMEOUT = 10
FAIL_RETRY = 30        # 抓取失败后多久再试（秒）

DEEPSEEK_BALANCE_URL = "https://api.deepseek.com/user/balance"
IP_LOOKUP_URL = "http://ip-api.com/json/?fields=status,country,regionName,city,lat,lon"

# 供应商预设：名称 / 订阅网址（API base）/ 余额解析类型
PROVIDERS = [
    {"name": "DeepSeek 官方", "url": "https://api.deepseek.com", "kind": "deepseek"},
    {"name": "Moonshot (Kimi)", "url": "https://api.moonshot.cn", "kind": "moonshot"},
    {"name": "Moonshot (Kimi) 国际", "url": "https://api.moonshot.ai", "kind": "moonshot"},
    {"name": "SiliconFlow 国际", "url": "https://api.siliconflow.com", "kind": "siliconflow"},
    {"name": "OpenRouter", "url": "https://openrouter.ai/api", "kind": "openrouter"},
]
GEOCODING_URL = "https://geocoding-api.open-meteo.com/v1/search"
GEOCODING_GET_URL = "https://geocoding-api.open-meteo.com/v1/get"
NOMINATIM_URL = "https://nominatim.openstreetmap.org/search"
NOMINATIM_UA = "DesktopTokenShare/0.1 (personal desktop widget)"   # OSM 要求自定义 UA
WEATHER_URL = "https://api.open-meteo.com/v1/forecast"

DEFAULT_CONFIG = {
    "serial_port": "COM10",
    "baud": 115200,
    "proxy": "",
    "deepseek_key": "",
    "provider": "DeepSeek 官方",
    "api_base": "https://api.deepseek.com",
    "city": "",
    "model": "DeepSeek",
    "italic_model": False,
    "italic_weather": False,
    "flip_vertical": False,
    "wifi_list": [],
    "boot_wait_sec": 20,
    "refresh_sec": 180,
    "wifi_control": False,     # 通过 WiFi（HTTP POST /push）推给 8266，不用串口
    "esp_ip": "",              # 8266 的 IP（留空 → 自动 UDP 发现）
}

CONFIG = dict(DEFAULT_CONFIG)
OPENER = None

# caches: key -> (last_fetch_ts, data)
CACHE = {"deepseek": (0.0, {"amount": None, "unit": None}),
         "weather": (0.0, {"location": None, "days": []})}


def load_config():
    try:
        with open(CONFIG_PATH, "r", encoding="utf-8") as f:
            raw = json.load(f)
    except FileNotFoundError:
        print("[fatal] config file not found: %s" % CONFIG_PATH)
        print("        copy host/config.example.json to host/config.json and fill in your keys.")
        raise SystemExit(1)
    except Exception as exc:
        print("[fatal] cannot read config %s: %s" % (CONFIG_PATH, exc))
        raise SystemExit(1)

    cfg = dict(DEFAULT_CONFIG)
    if isinstance(raw, dict):
        cfg.update(raw)
    cfg["serial_port"] = str(cfg.get("serial_port") or "COM10").strip()
    try:
        cfg["baud"] = int(cfg.get("baud") or 115200)
    except (TypeError, ValueError):
        cfg["baud"] = 115200
    cfg["proxy"] = str(cfg.get("proxy") or "").strip()
    cfg["deepseek_key"] = str(cfg.get("deepseek_key") or "").strip()
    cfg["provider"] = str(cfg.get("provider") or "DeepSeek 官方").strip()
    cfg["api_base"] = str(cfg.get("api_base") or "").strip().rstrip("/")
    if not cfg["api_base"]:
        cfg["api_base"] = "https://api.deepseek.com"
        for pv in PROVIDERS:
            if pv["name"] == cfg["provider"]:
                cfg["api_base"] = pv["url"]
                break
    cfg["city"] = str(cfg.get("city") or "").strip()
    cfg["city_id"] = str(cfg.get("city_id") or "").strip()
    cfg["model"] = str(cfg.get("model") or "DeepSeek").strip() or "DeepSeek"
    # 斜体开关：italic_model / italic_weather 独立；兼容旧版单一 "italic" 键
    legacy = raw.get("italic") if isinstance(raw, dict) else None
    if isinstance(raw, dict):
        if "italic_model" not in raw and legacy is not None:
            cfg["italic_model"] = legacy
        if "italic_weather" not in raw and legacy is not None:
            cfg["italic_weather"] = legacy
    cfg["italic_model"] = bool(cfg.get("italic_model", False))
    cfg["italic_weather"] = bool(cfg.get("italic_weather", False))
    cfg["flip_vertical"] = bool(cfg.get("flip_vertical", False))   # 上下反转（分光棱镜用）
    cfg["wifi_control"] = bool(cfg.get("wifi_control", False))     # 通过 WiFi 控制 8266
    cfg["esp_ip"] = str(cfg.get("esp_ip") or "").strip()
    # ---- 8266 自联网设置 ----
    def _clampi(v, lo, hi, dflt):
        try:
            iv = int(v)
        except (TypeError, ValueError):
            return dflt
        return max(lo, min(hi, iv))

    cfg["boot_wait_sec"] = _clampi(cfg.get("boot_wait_sec"), 0, 60, 20)
    cfg["refresh_sec"] = _clampi(cfg.get("refresh_sec"), 60, 43200, 180)
    raw_list = raw.get("wifi_list") if isinstance(raw, dict) else None
    if isinstance(raw_list, list):
        wl = raw_list
    else:
        wl = []
        legacy_ssid = str(cfg.get("wifi_ssid") or "").strip()
        if legacy_ssid:
            wl = [{"ssid": legacy_ssid, "pass": str(cfg.get("wifi_pass") or "")}]
    clean = []
    for e in wl:
        if isinstance(e, dict):
            ss = str(e.get("ssid") or "").strip()
            if ss:
                clean.append({"ssid": ss, "pass": str(e.get("pass") or "")})
    cfg["wifi_list"] = clean[:5]
    return cfg


def make_opener(proxy):
    if proxy:
        handler = urllib.request.ProxyHandler({"http": proxy, "https": proxy})
        return urllib.request.build_opener(handler)
    return urllib.request.build_opener(urllib.request.ProxyHandler({}))


DIRECT_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def http_get_json(url, headers=None, retries=2, opener=None):
    op = opener or OPENER
    last = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers=headers or {}, method="GET")
            with op.open(req, timeout=REQUEST_TIMEOUT) as resp:
                raw = resp.read()
            return json.loads(raw.decode("utf-8"))
        except Exception as exc:
            last = exc
            if attempt < retries - 1:
                time.sleep(1)
    raise last


def _provider_kind(base, provider=""):
    b = (base or "").rstrip("/").lower()
    for pv in PROVIDERS:
        if pv["url"].rstrip("/").lower() == b:
            return pv["kind"]
    host = b.split("//")[-1].split("/")[0]
    if "moonshot" in host or "kimi" in host:
        return "moonshot"
    if "siliconflow" in host:
        return "siliconflow"
    if "openrouter" in host:
        return "openrouter"
    if "deepseek" in host:
        return "deepseek"
    for pv in PROVIDERS:
        if pv["name"] == provider:
            return pv["kind"]
    return "deepseek"      # 自定义网址默认按 DeepSeek 兼容格式（/user/balance）


def fetch_deepseek():
    key = CONFIG.get("deepseek_key") or ""
    if not key:
        return {"amount": None, "unit": None}
    base = (CONFIG.get("api_base") or "https://api.deepseek.com").rstrip("/")
    kind = _provider_kind(base, CONFIG.get("provider", ""))
    hdr = {"Authorization": "Bearer " + key, "Accept": "application/json"}
    try:
        if kind == "moonshot":
            data = http_get_json(base + "/v1/users/me/balance", hdr)
            d = data.get("data") or {}
            bal = d.get("available_balance")
            if bal is None:
                raise ValueError("no data.available_balance")
            unit = "USD" if ("moonshot.ai" in base.lower() or "moonshot.com" in base.lower()) else "CNY"
            return {"amount": str(round(float(bal), 2)), "unit": unit}
        if kind == "siliconflow":
            data = http_get_json(base + "/v1/user/info", hdr)
            d = data.get("data") or {}
            bal = d.get("totalBalance")
            if bal is None:
                raise ValueError("no data.totalBalance")
            return {"amount": str(round(float(bal), 2)), "unit": "CNY"}
        if kind == "openrouter":
            data = http_get_json(base + "/v1/credits", hdr)
            d = data.get("data") or {}
            remaining = float(d.get("total_credits", 0)) - float(d.get("total_usage", 0))
            return {"amount": str(round(remaining, 2)), "unit": "USD"}
        # deepseek 官方 / 自定义（DeepSeek 兼容 /user/balance）
        data = http_get_json(base + "/user/balance", hdr)
        first = data["balance_infos"][0]
        return {"amount": str(first["total_balance"]), "unit": first.get("currency")}
    except Exception as exc:
        print("[refresh] deepseek failed: %s" % exc, flush=True)
        return {"amount": None, "unit": None}
def _geocode_nominatim(query, count=10):
    """Open-Meteo 地理编码查不到的中文小城市 → 回退 OSM Nominatim。
    返回与 geocode_search 相同结构；id 为 None，附带英文名 en（用于屏幕显示）。"""
    qs = urllib.parse.urlencode({
        "q": query, "format": "jsonv2", "limit": str(max(1, min(int(count), 20))),
        "accept-language": "zh", "addressdetails": "1", "namedetails": "1",
        "featuretype": "city",
    })
    data = http_get_json("%s?%s" % (NOMINATIM_URL, qs),
                         headers={"User-Agent": NOMINATIM_UA}, retries=1)
    out = []
    for r in (data if isinstance(data, list) else []):
        try:
            lat, lon = float(r["lat"]), float(r["lon"])
        except (KeyError, TypeError, ValueError):
            continue
        nd = r.get("namedetails") or {}
        addr = r.get("address") or {}
        # 英文名优先短名（Fushun 而不是 Fushun City）：8266 脱机自取要用它做 Open-Meteo 搜索，
        # 带 City 后缀的 "Fushun City" 在 Open-Meteo 地理编码里查不到
        en = (nd.get("short_name:en") or nd.get("name:en") or nd.get("int_name") or r.get("name") or "").strip()
        if en.endswith(" City"):
            en = en[:-5].strip()
        out.append({
            "id": None,
            "name": r.get("name") or "",
            "admin1": addr.get("state") or addr.get("province") or "",
            "country": addr.get("country") or "",
            "lat": lat,
            "lon": lon,
            "en": en,
        })
    return out


def geocode_search(query, count=10):
    """城市搜索：返回候选列表 [{name, admin1, country, lat, lon}, ...]（中英文均可）。
    Open-Meteo 优先；查不到（如 抚顺 这类未被中文索引的小城市）→ 回退 OSM Nominatim。"""
    url = ("%s?name=%s&count=%d&language=zh&format=json"
           % (GEOCODING_URL, urllib.parse.quote(query), count))
    data = http_get_json(url)
    out = []
    for r in (data.get("results") or []):
        out.append({
            "id": r.get("id"),
            "name": r.get("name", ""),
            "admin1": r.get("admin1", ""),
            "country": r.get("country", ""),
            "lat": r.get("latitude"),
            "lon": r.get("longitude"),
        })
    if not out:
        try:
            out = _geocode_nominatim(query, count)
        except Exception as exc:
            print("[geocode] nominatim fallback failed: %s" % exc, flush=True)
    return out


def to_ascii(s):
    """屏幕只有 ASCII 字库：弯引号转直引号，其余非 ASCII 字符替换为 ?。"""
    s = (s or "").replace("’", "'").replace("‘", "'").replace("“", '"').replace("”", '"')
    return "".join(ch if 32 <= ord(ch) < 127 else "?" for ch in s)


def get_location():
    city = CONFIG.get("city") or ""
    city_id = CONFIG.get("city_id") or ""
    if city_id.startswith("osm:"):
        # OSM 候选：city_id 形如 osm:<lat>,<lon>|<英文名>，直接可用（不再查网络）
        try:
            coords, _, en = city_id[4:].partition("|")
            lat_s, _, lon_s = coords.partition(",")
            return float(lat_s), float(lon_s), to_ascii(en.strip() or city)
        except Exception as exc:
            print("[weather] osm city_id parse failed: %s (fallback name)" % exc, flush=True)
    if city_id:
        try:
            r = http_get_json("%s?id=%s&language=zh" % (GEOCODING_GET_URL, urllib.parse.quote(city_id)))
            lat, lon = r["latitude"], r["longitude"]
            disp = r.get("name", city)
            try:
                en = http_get_json("%s?id=%s&language=en" % (GEOCODING_GET_URL, urllib.parse.quote(city_id)))
                if en.get("name"):
                    disp = en["name"]
            except Exception as exc:
                print("[weather] en name lookup failed: %s" % exc, flush=True)
            return lat, lon, to_ascii(disp)
        except Exception as exc:
            print("[weather] city_id lookup failed: %s (fallback name)" % exc, flush=True)
    if city:
        try:
            url = ("%s?name=%s&count=1&language=zh&format=json"
                   % (GEOCODING_URL, urllib.parse.quote(city)))
            data = http_get_json(url)
            r = data["results"][0]
            lat, lon = r["latitude"], r["longitude"]
            disp = r.get("name", city)        # 中文名（给日志/回退用）
            rid = r.get("id")
            if rid is not None:
                try:
                    # 按 id 取英文名用于屏幕显示（固件仅 ASCII 字库，例如 西安 → Xi'an）
                    en = http_get_json("%s?id=%s&language=en" % (GEOCODING_GET_URL, rid))
                    if en.get("name"):
                        disp = en["name"]
                except Exception as exc:
                    print("[weather] en name lookup failed: %s" % exc, flush=True)
            return lat, lon, to_ascii(disp)
        except Exception as exc:
            print("[weather] geocoding failed: %s" % exc, flush=True)
    try:
        # IP 定位强制直连，避免代理/VPN 让定位跑偏
        data = http_get_json(IP_LOOKUP_URL, opener=DIRECT_OPENER)
        if data.get("status") == "success":
            name = data.get("city") or data.get("regionName") or "?"
            return data["lat"], data["lon"], to_ascii(name)
    except Exception as exc:
        print("[weather] ip lookup failed: %s" % exc, flush=True)
    return None


def weather_label(code):
    if code == 0:
        return "Sun"
    if code == 1:
        return "Clr"
    if code == 2:
        return "PCld"
    if code == 3:
        return "Cld"
    if code in (45, 48):
        return "Fog"
    if 51 <= code <= 57:
        return "Drzl"
    if 61 <= code <= 67:
        return "Rain"
    if 71 <= code <= 77:
        return "Snow"
    if 80 <= code <= 82:
        return "Shwr"
    if 85 <= code <= 86:
        return "Snow"
    if 95 <= code <= 99:
        return "Strm"
    return "?"


def fetch_weather():
    empty = {"location": None, "days": []}
    loc = get_location()
    if loc is None:
        return empty
    lat, lon, name = loc
    try:
        url = ("%s?latitude=%.4f&longitude=%.4f"
               "&daily=temperature_2m_max,temperature_2m_min,weathercode"
               "&timezone=auto&past_days=1&forecast_days=2" % (WEATHER_URL, lat, lon))
        data = http_get_json(url)
        daily = data["daily"]
        times = daily["time"]
        tmax = daily["temperature_2m_max"]
        tmin = daily["temperature_2m_min"]
        codes = daily["weathercode"]
        days = []
        for i in range(len(times)):
            days.append({
                "date": times[i][5:],
                "cond": weather_label(int(codes[i])),
                "max": str(round(float(tmax[i]))),
                "min": str(round(float(tmin[i]))),
            })
        return {"location": name, "days": days}
    except Exception as exc:
        print("[weather] forecast failed: %s" % exc, flush=True)
        return empty


def _is_good(key, d):
    """判断抓取结果是否有效（fetcher 失败时会返回空值而不是抛异常）。"""
    if not isinstance(d, dict):
        return False
    if key == "deepseek":
        return bool(d.get("amount"))
    if key == "weather":
        return bool(d.get("days"))
    return True


def cached(key, ttl, fetcher):
    now = time.time()
    ts, data = CACHE[key]
    if now - ts > ttl:
        try:
            new = fetcher()
        except Exception as exc:
            print("[cache] %s fetch error: %s" % (key, exc), flush=True)
            new = None
        if _is_good(key, new):
            CACHE[key] = (now, new)
            data = new
        else:
            # 抓取失败：保留旧数据，FAIL_RETRY 秒后重试（不能按整 TTL 缓存失败）
            CACHE[key] = (now - ttl + FAIL_RETRY, data)
            print("[cache] %s 抓取失败，%d 秒后重试（保留旧值）" % (key, FAIL_RETRY), flush=True)
    return data


def build_snapshot():
    wx = cached("weather", WEATHER_TTL, fetch_weather)
    return {
        "ok": True,
        "ts": int(time.time()),
        "model": CONFIG.get("model") or "DeepSeek",
        "italic_model": bool(CONFIG.get("italic_model", False)),
        "italic_weather": bool(CONFIG.get("italic_weather", False)),
        "flip_vertical": bool(CONFIG.get("flip_vertical", False)),
        "wifi": CONFIG.get("wifi_list", []),
        "boot_wait": int(CONFIG.get("boot_wait_sec", 20)),
        "refresh": int(CONFIG.get("refresh_sec", 180)),
        # 脱机自取参数：8266 存 EEPROM，上位机关闭后自行联网时使用
        "self": {
            "key": CONFIG.get("deepseek_key", "") or "",
            "base": CONFIG.get("api_base", "") or "",
            "city": (lambda s: s if s.replace("?", "").strip() else "")((wx or {}).get("location") or ""),
            "kind": _provider_kind(CONFIG.get("api_base") or "", CONFIG.get("provider", "")),
        },
        "deepseek": cached("deepseek", int(CONFIG.get("refresh_sec", 180)), fetch_deepseek),
        "weather": wx,
    }


# ---------------- 上位机 → ESP8266 WiFi 控制 ----------------
# 板子连上 WiFi 后起 HTTP 服务（POST /push，body 即快照 JSON）和 UDP 发现（9999）。
ESP_WIFI_PORT = 8080
DISCOVER_PORT = 9999
DISCOVER_MSG = b"TS_DISCOVER"


def discover_esp(timeout=2.0):
    """UDP 广播找板子：板子收到 TS_DISCOVER 回 'TS_HERE <ip>'。找不到返回 ''。
    同时发 255.255.255.255 和各本机网段的定向广播（多网卡/有 VPN 时全局广播可能走错网卡）。"""
    import socket
    targets = {"255.255.255.255"}
    try:
        t = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            t.connect(("8.8.8.8", 80))              # 不真正发包，只为取主出口 IP
            targets.add(".".join(t.getsockname()[0].split(".")[:3] + ["255"]))
        finally:
            t.close()
    except Exception:
        pass
    try:
        for ip in socket.gethostbyname_ex(socket.gethostname())[2]:
            if ip.count(".") == 3 and not ip.startswith("127."):
                targets.add(".".join(ip.split(".")[:3] + ["255"]))
    except Exception:
        pass
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.settimeout(0.4)
    try:
        deadline = time.time() + timeout
        sent = 0.0
        while time.time() < deadline:
            if time.time() - sent > 0.6:            # 每 0.6s 再广播一轮
                sent = time.time()
                for t in targets:
                    try:
                        s.sendto(DISCOVER_MSG, (t, DISCOVER_PORT))
                    except Exception:
                        pass
            try:
                data, addr = s.recvfrom(128)
            except socket.timeout:
                continue
            if data.strip().startswith(b"TS_HERE"):
                return addr[0]
    except Exception as exc:
        print("[wifi] discover failed: %s" % exc, flush=True)
    finally:
        s.close()
    return ""


def push_wifi(payload, ip, port=ESP_WIFI_PORT, timeout=5):
    """把快照 JSON 以 HTTP POST 推到板子（直连不走代理）。成功返回 True。"""
    req = urllib.request.Request(
        "http://%s:%d/push" % (ip, port), data=payload, method="POST",
        headers={"Content-Type": "application/json"})
    with DIRECT_OPENER.open(req, timeout=timeout) as resp:
        return 200 <= resp.status < 300


def main():
    global CONFIG, OPENER
    if serial is None:
        print("[fatal] pyserial not installed. Run:  pip install pyserial")
        raise SystemExit(1)

    CONFIG = load_config()
    OPENER = make_opener(CONFIG["proxy"])

    ser = None
    last_disc = 0.0
    while True:
        if CONFIG.get("wifi_control"):
            if ser is not None:                    # 切到 WiFi 模式：释放串口
                try:
                    ser.close()
                except Exception:
                    pass
                ser = None
            ip = CONFIG.get("esp_ip") or ""
            if not ip and time.time() - last_disc > 5:
                last_disc = time.time()
                ip = discover_esp(1.5)
                if ip:
                    print("[host] found ESP at %s" % ip, flush=True)
            if not ip:
                print("[host] wifi: esp not found (set esp_ip or wait)", flush=True)
                time.sleep(5)
                continue
            try:
                payload = json.dumps(build_snapshot(), ensure_ascii=False).encode("utf-8")
                push_wifi(payload, ip)
                print("[host] pushed %d bytes via WiFi %s" % (len(payload), ip), flush=True)
            except Exception as exc:
                print("[host] wifi push failed: %s" % exc, flush=True)
            time.sleep(REFRESH_INTERVAL)
            continue

        if ser is None:
            try:
                # 先设好 DTR/RTS 再 open，避免打开瞬间的默认电平把板子复位
                ser = serial.Serial()
                ser.port = CONFIG["serial_port"]
                ser.baudrate = CONFIG["baud"]
                ser.timeout = 1
                ser.dtr = False
                ser.rts = False
                ser.open()
                print("[host] serial open %s @ %d" % (CONFIG["serial_port"], CONFIG["baud"]),
                      flush=True)
            except Exception as exc:
                print("[host] cannot open %s: %s (retry in 5s)"
                      % (CONFIG["serial_port"], exc), flush=True)
                time.sleep(5)
                continue

        try:
            line = json.dumps(build_snapshot(), ensure_ascii=False) + "\n"
            ser.write(line.encode("utf-8"))
            ser.flush()
            print("[host] pushed %d bytes" % len(line.encode("utf-8")), flush=True)
        except Exception as exc:
            print("[host] serial write failed: %s" % exc, flush=True)
            try:
                ser.close()
            except Exception:
                pass
            ser = None
            continue

        time.sleep(REFRESH_INTERVAL)


if __name__ == "__main__":
    main()
