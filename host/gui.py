#!/usr/bin/env python3
"""Desktop Token Share 上位机 — 图形界面 (tkinter, Python 标准库)

- 在界面里修改 模型名称 / DeepSeek API Key / 天气城市 / 串口 / 波特率 / 推送方式
- 显示选项：模型名称斜体、天气部分斜体、上下反转（分光棱镜）、开机自启
- 「WiFi 控制」：用 WiFi（HTTP POST）推送，不用串口；可用 UDP 自动发现板子 IP
- 「下载程序到 8266」：调用 PlatformIO（pio run -t upload）烧录固件
- 点「保存并应用」写入 config.json 并立即生效（不用重启）
- 后台线程按 server.py 的逻辑抓取数据，通过串口或 WiFi 推给 ESP8266
- 下方日志窗口实时显示推送状态

运行:  python host/gui.py
"""

import glob
import json
import os
import queue
import shutil
import subprocess
import sys
import threading
import time
from collections import deque

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import server as bridge

import tkinter as tk
from tkinter import ttk, messagebox

try:
    import winreg
except ImportError:
    winreg = None

try:
    from serial.tools import list_ports
except Exception:
    list_ports = None

LOGQ = queue.Queue()
UIQ = queue.Queue()   # 跨线程 → 主线程的 UI 事件（如城市搜索结果），在 pump 里消费
WORKER = {"stop": False, "reopen": False, "pause": False, "push_now": False}


def _find_pio():
    """找 PlatformIO 命令行（pio / platformio）。找不到返回 None。"""
    w = shutil.which("pio") or shutil.which("platformio")
    if w:
        return w
    cands = []
    appdata = os.environ.get("APPDATA", "")
    if appdata:
        cands += glob.glob(os.path.join(appdata, "Python", "Python3*", "Scripts", "pio.exe"))
    cands.append(os.path.join(os.path.dirname(sys.executable), "Scripts", "pio.exe"))
    cands += glob.glob(os.path.join(os.path.expanduser("~"), ".platformio", "penv",
                                    "Scripts", "platformio.exe"))
    for c in cands:
        if c and os.path.exists(c):
            return c
    return None

RUN_KEY = r"Software\Microsoft\Windows\CurrentVersion\Run"
RUN_NAME = "DesktopTokenShareHost"

# 配色
BG = "#eef1f6"
CARD = "#ffffff"
BORDER = "#d9dee8"
ACCENT = "#2563eb"
ACCENT_D = "#1d4ed8"
TEXT = "#1f2937"
MUTED = "#6b7280"
LOG_BG = "#0f172a"
LOG_FG = "#cbd5e1"
FONT = "Microsoft YaHei UI"


def _pythonw_exe():
    exe = sys.executable
    cand = os.path.join(os.path.dirname(exe), "pythonw.exe")
    return cand if os.path.exists(cand) else exe


def autostart_enabled():
    if winreg is None:
        return False
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY) as k:
            v, _ = winreg.QueryValueEx(k, RUN_NAME)
            return bool(v)
    except OSError:
        return False


def set_autostart(enable):
    if winreg is None:
        return False
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY, 0, winreg.KEY_SET_VALUE) as k:
            if enable:
                cmd = '"%s" "%s"' % (_pythonw_exe(), os.path.join(HERE, "gui.py"))
                winreg.SetValueEx(k, RUN_NAME, 0, winreg.REG_SZ, cmd)
            else:
                try:
                    winreg.DeleteValue(k, RUN_NAME)
                except FileNotFoundError:
                    pass
        return True
    except OSError as exc:
        log("[gui] autostart error: %s" % exc)
        return False


def log(msg):
    LOGQ.put(time.strftime("%H:%M:%S ") + str(msg))


class _StdoutToLog:
    """把 server.py 里 print 出来的日志也转发到界面日志框。"""
    def write(self, s):
        s = s.strip()
        if s:
            log(s)

    def flush(self):
        pass


def worker_loop():
    ser = None
    last_push = 0.0
    last_disc = 0.0
    while not WORKER["stop"]:
        if WORKER.get("pause"):        # 烧录固件期间：让出串口、暂停推送
            if ser is not None:
                try:
                    ser.close()
                except Exception:
                    pass
                ser = None
            time.sleep(0.1)
            continue
        cfg = bridge.CONFIG
        wifi_ctl = bool(cfg.get("wifi_control", False))

        if wifi_ctl:
            if ser is not None:            # 切到 WiFi 模式：释放串口
                try:
                    ser.close()
                except Exception:
                    pass
                ser = None
            WORKER["reopen"] = False
        elif ser is None or WORKER["reopen"]:
            if ser is not None:
                try:
                    ser.close()
                except Exception:
                    pass
                ser = None
            WORKER["reopen"] = False
            try:
                # 先设好 DTR/RTS 再 open，避免打开瞬间的默认电平把板子复位
                ser = bridge.serial.Serial()
                ser.port = cfg["serial_port"]
                ser.baudrate = int(cfg["baud"])
                ser.timeout = 1
                ser.dtr = False
                ser.rts = False
                ser.open()
                log("[host] serial open %s @ %d" % (cfg["serial_port"], int(cfg["baud"])))
                UIQ.put(("host_status", "串口 %s" % cfg["serial_port"], ""))
                last_push = 0.0
            except Exception as exc:
                log("[host] cannot open %s: %s (retry in 5s)" % (cfg["serial_port"], exc))
                UIQ.put(("host_status", "串口 %s 未连接" % cfg["serial_port"], ""))
                time.sleep(5)
                continue

        if WORKER.get("push_now") or time.time() - last_push >= bridge.REFRESH_INTERVAL:
            WORKER["push_now"] = False
            last_push = time.time()
            try:
                snap = bridge.build_snapshot()
                payload = json.dumps(snap, ensure_ascii=False).encode("utf-8")
                ds = snap.get("deepseek", {})
                w = snap.get("weather", {})
                if wifi_ctl:
                    ip = (cfg.get("esp_ip") or "").strip()
                    if not ip and time.time() - last_disc > 5:
                        last_disc = time.time()
                        ip = bridge.discover_esp(1.5)
                        if ip:
                            log("[host] 发现 ESP8266: %s" % ip)
                    if not ip:
                        log("[host] WiFi 推送：未找到 ESP（填 IP 或点「搜索」）")
                        UIQ.put(("host_status", "WiFi 未找到设备", ""))
                    else:
                        bridge.push_wifi(payload, ip)
                        UIQ.put(("host_status", "WiFi %s" % ip, ""))
                        log("[host] pushed %dB via WiFi %s | %s %s | weather=%s" % (
                            len(payload), ip, ds.get("amount"), ds.get("unit"), w.get("location")))
                else:
                    ser.write(payload + b"\n")
                    ser.flush()
                    log("[host] pushed %dB | %s %s | weather=%s" % (
                        len(payload), ds.get("amount"), ds.get("unit"), w.get("location")))
            except Exception as exc:
                if wifi_ctl:
                    log("[host] wifi push failed: %s" % exc)
                    UIQ.put(("host_status", "WiFi 推送失败", ""))
                else:
                    log("[host] serial write failed: %s" % exc)
                    try:
                        ser.close()
                    except Exception:
                        pass
                    ser = None
        time.sleep(0.2)


class App:
    def __init__(self, root):
        self.root = root
        root.title("Desktop Token Share 上位机")
        root.geometry("940x680")
        root.minsize(880, 620)
        root.configure(bg=BG)

        self._setup_style()
        cfg = bridge.CONFIG

        # ── 顶部标题栏 ──
        head = tk.Frame(root, bg=ACCENT)
        head.pack(fill="x")
        tk.Label(head, text="Desktop Token Share", bg=ACCENT, fg="white",
                 font=(FONT, 15, "bold")).pack(side="left", padx=(16, 0), pady=10)
        tk.Label(head, text="上位机 · DeepSeek 余额 / 天气 → ESP8266", bg=ACCENT,
                 fg="#dbeafe", font=(FONT, 9)).pack(side="left", padx=(10, 0), pady=(16, 10))
        self.var_status = tk.StringVar(value="● 运行中 · 每 %d 秒推送" % bridge.REFRESH_INTERVAL)
        tk.Label(head, textvariable=self.var_status, bg=ACCENT, fg="#bbf7d0",
                 font=(FONT, 10)).pack(side="right", padx=(0, 16))

        main = tk.Frame(root, bg=BG)
        main.pack(fill="both", expand=True, padx=14, pady=8)
        main.columnconfigure(0, weight=1, uniform="col")
        main.columnconfigure(1, weight=1, uniform="col")
        main.rowconfigure(0, weight=1)
        colL = tk.Frame(main, bg=BG)
        colL.grid(row=0, column=0, sticky="nsew", padx=(0, 7))
        colR = tk.Frame(main, bg=BG)
        colR.grid(row=0, column=1, sticky="nsew", padx=(7, 0))

        # ══════════ 左列 ══════════
        # ── 卡片：模型与账号 ──
        inner = self._card(colL, "模型与账号")
        inner.columnconfigure(1, weight=1)

        tk.Label(inner, text="模型名称（屏幕显示）", bg=CARD, fg=TEXT, font=(FONT, 10)
                 ).grid(row=0, column=0, sticky="w", pady=2)
        self.var_model = tk.StringVar(value=cfg.get("model", "DeepSeek"))
        ttk.Entry(inner, textvariable=self.var_model).grid(
            row=0, column=1, sticky="ew", pady=2, padx=(12, 0))

        tk.Label(inner, text="供应商", bg=CARD, fg=TEXT, font=(FONT, 10)
                 ).grid(row=1, column=0, sticky="w", pady=2)
        self.provider_presets = bridge.PROVIDERS
        prov_names = [p["name"] for p in self.provider_presets] + ["自定义"]
        self.var_provider = tk.StringVar(value=cfg.get("provider", "DeepSeek 官方"))
        self.cmb_provider = ttk.Combobox(inner, textvariable=self.var_provider, values=prov_names)
        self.cmb_provider.grid(row=1, column=1, sticky="ew", pady=2, padx=(12, 0))
        self.cmb_provider.bind("<<ComboboxSelected>>", self.provider_selected)

        tk.Label(inner, text="订阅网址", bg=CARD, fg=TEXT, font=(FONT, 10)
                 ).grid(row=2, column=0, sticky="w", pady=2)
        self.var_api_base = tk.StringVar(value=cfg.get("api_base", "https://api.deepseek.com"))
        ttk.Entry(inner, textvariable=self.var_api_base).grid(
            row=2, column=1, sticky="ew", pady=2, padx=(12, 0))

        tk.Label(inner, text="API Key", bg=CARD, fg=TEXT, font=(FONT, 10)
                 ).grid(row=3, column=0, sticky="w", pady=2)
        krow = tk.Frame(inner, bg=CARD)
        krow.grid(row=3, column=1, sticky="ew", pady=2, padx=(12, 0))
        krow.columnconfigure(0, weight=1)
        self.var_key = tk.StringVar(value=cfg.get("deepseek_key", ""))
        self.ent_key = ttk.Entry(krow, textvariable=self.var_key, show="*")
        self.ent_key.grid(row=0, column=0, sticky="ew")
        self.var_show = tk.BooleanVar(value=False)
        ttk.Checkbutton(krow, text="显示", variable=self.var_show,
                        command=self.toggle_key, style="Card.TCheckbutton"
                        ).grid(row=0, column=1, padx=(8, 0))

        tk.Label(inner, text="天气城市", bg=CARD, fg=TEXT, font=(FONT, 10)
                 ).grid(row=4, column=0, sticky="w", pady=2)
        crow = tk.Frame(inner, bg=CARD)
        crow.grid(row=4, column=1, sticky="ew", pady=2, padx=(12, 0))
        crow.columnconfigure(0, weight=1)
        self.city_map = {}
        # 按现有配置恢复 city_id，否则重启后改别的参数再保存会把 city_id 清空
        _cid = str(cfg.get("city_id") or "").strip()
        _city = str(cfg.get("city") or "").strip()
        self.city_pick = (_city, _cid) if (_city and _cid) else None
        self.var_city = tk.StringVar(value=cfg.get("city", ""))
        self.cmb_city = ttk.Combobox(crow, textvariable=self.var_city)
        self.cmb_city.grid(row=0, column=0, sticky="ew")
        self.cmb_city.bind("<<ComboboxSelected>>", self.city_selected)
        self.cmb_city.bind("<Return>", lambda e: self.search_city())
        ttk.Button(crow, text="搜索", style="Small.TButton",
                   command=self.search_city).grid(row=0, column=1, padx=(6, 0))
        tk.Label(crow, text="留空=IP定位", bg=CARD, fg=MUTED, font=(FONT, 9)
                 ).grid(row=0, column=2, padx=(6, 0))

        # ── 卡片：串口连接 ──
        inner = self._card(colL, "串口连接")
        inner.columnconfigure(1, weight=1)

        tk.Label(inner, text="串口 / 波特率", bg=CARD, fg=TEXT, font=(FONT, 10)
                 ).grid(row=0, column=0, sticky="w", pady=2)
        prow = tk.Frame(inner, bg=CARD)
        prow.grid(row=0, column=1, sticky="ew", pady=2, padx=(12, 0))
        self.var_port = tk.StringVar(value=cfg.get("serial_port", "COM10"))
        ports = [p.device for p in list_ports.comports()] if list_ports else []
        if self.var_port.get() not in ports:
            ports = [self.var_port.get()] + ports
        # postcommand：每次展开下拉都重新扫描串口，热插拔无需重启 GUI
        self.cmb_port = ttk.Combobox(prow, textvariable=self.var_port, values=ports,
                                     width=10, postcommand=self.refresh_ports)
        self.cmb_port.pack(side="left")
        tk.Label(prow, text="波特率", bg=CARD, fg=TEXT, font=(FONT, 10)
                 ).pack(side="left", padx=(16, 6))
        self.var_baud = tk.StringVar(value=str(cfg.get("baud", 115200)))
        ttk.Entry(prow, textvariable=self.var_baud, width=9).pack(side="left")

        tk.Label(inner, text="推送方式", bg=CARD, fg=TEXT, font=(FONT, 10)
                 ).grid(row=1, column=0, sticky="w", pady=2)
        mrow = tk.Frame(inner, bg=CARD)
        mrow.grid(row=1, column=1, sticky="ew", pady=2, padx=(12, 0))
        self.var_wifi_ctl = tk.BooleanVar(value=bool(cfg.get("wifi_control", False)))
        self.btn_mode_com = tk.Button(mrow, text="COM 串口", font=(FONT, 11, "bold"),
                                      relief="flat", bd=0, padx=20, pady=6, cursor="hand2",
                                      command=lambda: self._set_mode(False))
        self.btn_mode_com.pack(side="left")
        self.btn_mode_wifi = tk.Button(mrow, text="WiFi", font=(FONT, 11, "bold"),
                                       relief="flat", bd=0, padx=20, pady=6, cursor="hand2",
                                       command=lambda: self._set_mode(True))
        self.btn_mode_wifi.pack(side="left", padx=(4, 0))
        self.var_wifi_ctl.trace_add("write", lambda *a: self._refresh_mode_switch())
        self._refresh_mode_switch()

        tk.Label(inner, text="ESP IP", bg=CARD, fg=TEXT, font=(FONT, 10)
                 ).grid(row=2, column=0, sticky="w", pady=2)
        wrow = tk.Frame(inner, bg=CARD)
        wrow.grid(row=2, column=1, sticky="ew", pady=2, padx=(12, 0))
        self.var_esp_ip = tk.StringVar(value=cfg.get("esp_ip", ""))
        ttk.Entry(wrow, textvariable=self.var_esp_ip, width=14).pack(side="left")
        ttk.Button(wrow, text="搜索", style="Small.TButton",
                   command=self.search_esp).pack(side="left", padx=(6, 0))
        tk.Label(wrow, text="WiFi 模式用 · 留空自动发现", bg=CARD, fg=MUTED,
                 font=(FONT, 9)).pack(side="left", padx=(6, 0))

        tk.Label(inner, text="固件烧录", bg=CARD, fg=TEXT, font=(FONT, 10)
                 ).grid(row=3, column=0, sticky="w", pady=2)
        frow = tk.Frame(inner, bg=CARD)
        frow.grid(row=3, column=1, sticky="ew", pady=2, padx=(12, 0))
        self.btn_flash = ttk.Button(frow, text="下载程序到 8266（首次/升级）",
                                    style="Small.TButton", command=self.flash_firmware)
        self.btn_flash.pack(side="left")
        tk.Label(frow, text="占用串口，烧完自动恢复", bg=CARD, fg=MUTED,
                 font=(FONT, 9)).pack(side="left", padx=(8, 0))

        # ── 卡片：显示与系统 ──
        inner = self._card(colL, "显示与系统")
        inner.columnconfigure(1, weight=1)

        self.var_italic_model = tk.BooleanVar(value=bool(cfg.get("italic_model", False)))
        ttk.Checkbutton(inner, text="模型名称斜体", variable=self.var_italic_model,
                        style="Card.TCheckbutton").grid(row=0, column=0, sticky="w", pady=2)
        self.var_italic_weather = tk.BooleanVar(value=bool(cfg.get("italic_weather", False)))
        ttk.Checkbutton(inner, text="天气部分斜体（地址 / Today / Tomorrow）",
                        variable=self.var_italic_weather,
                        style="Card.TCheckbutton").grid(row=1, column=0, sticky="w", pady=2)
        self.var_autostart = tk.BooleanVar(value=autostart_enabled())
        ttk.Checkbutton(inner, text="开机自启（登录 Windows 时自动启动本上位机）",
                        variable=self.var_autostart, command=self.toggle_autostart,
                        style="Card.TCheckbutton").grid(row=2, column=0, sticky="w", pady=2)
        self.var_flip = tk.BooleanVar(value=bool(cfg.get("flip_vertical", False)))
        ttk.Checkbutton(inner, text="上下反转（分光棱镜用：整屏上下镜像）",
                        variable=self.var_flip,
                        style="Card.TCheckbutton").grid(row=3, column=0, sticky="w", pady=2)
        self.btn_save = ttk.Button(inner, text="保存并应用", style="Accent.TButton",
                                   command=self.save)
        self.btn_save.grid(row=0, column=1, rowspan=4, sticky="e", padx=(16, 0))
        tk.Label(inner, text="（改动自动保存：点击别处 / 回车立即应用，停 10 秒无操作自动应用）", bg=CARD,
                 fg=MUTED, font=(FONT, 9)).grid(row=4, column=0, columnspan=2, sticky="w", pady=(2, 0))

        # ══════════ 右列 ══════════
        # ── 卡片：8266 自联网设置 ──
        inner = self._card(colR, "8266 自联网设置（上位机关闭时自动连接）")
        inner.columnconfigure(1, weight=1)
        inner.columnconfigure(2, weight=1)

        wl = cfg.get("wifi_list") or []
        self.wifi_vars = []
        self.wifi_pass_entries = []
        for i in range(5):
            ssid = wl[i]["ssid"] if i < len(wl) else ""
            pw = wl[i]["pass"] if i < len(wl) else ""
            tk.Label(inner, text="WiFi %d%s" % (i + 1, " ★" if i == 0 else ""),
                     bg=CARD, fg=TEXT, font=(FONT, 10)
                     ).grid(row=i, column=0, sticky="w", pady=2)
            vs = tk.StringVar(value=ssid)
            vp = tk.StringVar(value=pw)
            self.wifi_vars.append((vs, vp))
            ttk.Entry(inner, textvariable=vs).grid(row=i, column=1, sticky="ew", pady=2, padx=(8, 5))
            pe = ttk.Entry(inner, textvariable=vp, show="*")
            pe.grid(row=i, column=2, sticky="ew", pady=2)
            self.wifi_pass_entries.append(pe)

        brow = tk.Frame(inner, bg=CARD)
        brow.grid(row=5, column=0, columnspan=3, sticky="ew", pady=(8, 0))
        tk.Label(brow, text="开机等待上位机", bg=CARD, fg=TEXT, font=(FONT, 10)).pack(side="left")
        self.var_bootwait = tk.StringVar(value=str(cfg.get("boot_wait_sec", 20)))
        ttk.Entry(brow, textvariable=self.var_bootwait, width=4).pack(side="left", padx=(4, 2))
        tk.Label(brow, text="秒（0-60，0=不等直接连 WiFi）", bg=CARD, fg=MUTED,
                 font=(FONT, 9)).pack(side="left")

        brow1 = tk.Frame(inner, bg=CARD)
        brow1.grid(row=6, column=0, columnspan=3, sticky="ew", pady=(4, 0))
        tk.Label(brow1, text="刷新频率", bg=CARD, fg=TEXT, font=(FONT, 10)).pack(side="left")
        self.var_refresh = tk.StringVar(value=str(cfg.get("refresh_sec", 180)))
        ttk.Entry(brow1, textvariable=self.var_refresh, width=6).pack(side="left", padx=(22, 2))
        tk.Label(brow1, text="秒（60-43200，默认 180=3 分钟）", bg=CARD, fg=MUTED,
                 font=(FONT, 9)).pack(side="left")

        brow2 = tk.Frame(inner, bg=CARD)
        brow2.grid(row=7, column=0, columnspan=3, sticky="ew", pady=(4, 0))
        self.var_show_wifi = tk.BooleanVar(value=False)
        ttk.Checkbutton(brow2, text="显示密码", variable=self.var_show_wifi,
                        command=self.toggle_wifi_pass, style="Card.TCheckbutton"
                        ).pack(side="left")
        tk.Label(brow2, text="保存后写入 8266 EEPROM，断电不丢", bg=CARD, fg=MUTED,
                 font=(FONT, 9)).pack(side="left", padx=(10, 0))

        # ── 运行日志（右列，撑满剩余高度）──
        logf = tk.Frame(colR, bg=CARD, highlightbackground=BORDER, highlightthickness=1)
        logf.pack(fill="both", expand=True)
        lh = tk.Frame(logf, bg=CARD)
        lh.pack(fill="x", padx=12, pady=(6, 2))
        tk.Label(lh, text="运行日志", bg=CARD, fg=ACCENT, font=(FONT, 10, "bold")
                 ).pack(side="left")
        ttk.Button(lh, text="清空", style="Small.TButton",
                   command=self.clear_log).pack(side="right")
        holder = tk.Frame(logf, bg=CARD)
        holder.pack(fill="both", expand=True, padx=10, pady=(0, 8))
        self.txt = tk.Text(holder, height=8, state="disabled", wrap="none",
                           bg=LOG_BG, fg=LOG_FG, font=("Consolas", 9), relief="flat",
                           padx=8, pady=6, insertbackground=LOG_FG)
        self.txt.pack(side="left", fill="both", expand=True)
        sb = ttk.Scrollbar(holder, orient="vertical", command=self.txt.yview)
        self.txt.configure(yscrollcommand=sb.set)
        sb.pack(side="right", fill="y")

        # ── 自动保存 / 应用（防抖）：改动后 10 秒无操作、回车或点击别处 立即应用 ──
        self._dirty = False
        self._auto_job = None
        self._save_debounce_ms = 10000
        for v in (self.var_model, self.var_provider, self.var_api_base, self.var_key,
                  self.var_city, self.var_port, self.var_baud,
                  self.var_wifi_ctl, self.var_esp_ip, self.var_italic_model,
                  self.var_italic_weather, self.var_flip, self.var_bootwait, self.var_refresh):
            v.trace_add("write", self._on_cfg_changed)
        for (vs, vp) in self.wifi_vars:
            vs.trace_add("write", self._on_cfg_changed)
            vp.trace_add("write", self._on_cfg_changed)
        self._bind_edit_widgets(root)
        root.bind_all("<Button-1>", self._on_click_anywhere, add="+")
        root.bind("<Control-s>", lambda e: self.save())

    def _setup_style(self):
        st = ttk.Style()
        try:
            st.theme_use("clam")
        except tk.TclError:
            pass
        st.configure("TEntry", fieldbackground="white", padding=4, borderwidth=1)
        st.configure("TCombobox", fieldbackground="white", padding=3)
        st.configure("Card.TCheckbutton", background=CARD, foreground=TEXT, font=(FONT, 10))
        st.map("Card.TCheckbutton", background=[("active", CARD)])
        st.configure("Accent.TButton", background=ACCENT, foreground="white",
                     font=(FONT, 10, "bold"), padding=(16, 7), borderwidth=0)
        st.map("Accent.TButton",
               background=[("active", ACCENT_D), ("pressed", ACCENT_D)])
        st.configure("Small.TButton", font=(FONT, 9), padding=(8, 3))

    def _card(self, parent, title):
        outer = tk.Frame(parent, bg=CARD, highlightbackground=BORDER, highlightthickness=1)
        outer.pack(fill="x", pady=(0, 8))
        tk.Label(outer, text=title, bg=CARD, fg=ACCENT, font=(FONT, 10, "bold")
                 ).pack(anchor="w", padx=12, pady=(6, 2))
        inner = tk.Frame(outer, bg=CARD)
        inner.pack(fill="x", padx=12, pady=(0, 8))
        return inner

    def refresh_ports(self):
        ports = [p.device for p in list_ports.comports()] if list_ports else []
        cur = self.var_port.get().strip()
        if cur and cur not in ports:
            ports = [cur] + ports
        self.cmb_port.configure(values=ports)

    def provider_selected(self, event=None):
        name = self.var_provider.get().strip()
        for p in self.provider_presets:
            if p["name"] == name:
                self.var_api_base.set(p["url"])
                return
        # 自定义：保留当前订阅网址供手动修改

    def toggle_key(self):
        self.ent_key.configure(show="" if self.var_show.get() else "*")

    def toggle_wifi_pass(self):
        show = "" if self.var_show_wifi.get() else "*"
        for e in self.wifi_pass_entries:
            e.configure(show=show)

    def _set_mode(self, wifi):
        """推送方式开关：切换并立即应用。"""
        if bool(self.var_wifi_ctl.get()) == bool(wifi):
            return
        self.var_wifi_ctl.set(bool(wifi))
        self._apply_now()

    def _refresh_mode_switch(self):
        """推送方式大开关：COM 串口 / WiFi，当前选中项高亮。"""
        try:
            wifi = bool(self.var_wifi_ctl.get())
            for btn, active in ((self.btn_mode_com, not wifi), (self.btn_mode_wifi, wifi)):
                btn.configure(bg=(ACCENT if active else "#e5e7eb"),
                              fg=("white" if active else TEXT),
                              activebackground=(ACCENT_D if active else "#e5e7eb"),
                              activeforeground=("white" if active else TEXT))
        except Exception:
            pass

    def clear_log(self):
        self.txt.configure(state="normal")
        self.txt.delete("1.0", "end")
        self.txt.configure(state="disabled")

    def flash_firmware(self):
        port = (self.var_port.get().strip() or "COM10")
        if not messagebox.askyesno(
                "下载程序到 8266",
                "将用 PlatformIO 编译并烧录固件到 %s。\n\n"
                "烧录期间会占用串口并重启板子（数据推送暂停，烧完自动恢复）。\n继续吗？" % port):
            return
        pio = _find_pio()
        if not pio:
            messagebox.showerror("错误", "找不到 PlatformIO（pio）。请先安装 platformio。")
            return
        self.btn_flash.configure(state="disabled")
        WORKER["pause"] = True
        self.var_status.set("● 正在烧录固件到 %s…" % port)
        log("[gui] 开始烧录固件到 %s（%s）..." % (port, pio))
        threading.Thread(target=self._do_flash, args=(pio, port), daemon=True).start()

    def _do_flash(self, pio, port):
        proj = os.path.dirname(HERE)
        ok = False
        tail = deque(maxlen=15)          # 保留最近 15 行原始输出，失败时补打（esptool 的报错常不在白名单里）
        try:
            proc = subprocess.Popen(
                [pio, "run", "-t", "upload", "--upload-port", port],
                cwd=proj, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, encoding="utf-8", errors="replace")
            for line in proc.stdout:
                line = line.rstrip()
                tail.append(line)
                if (line.startswith(("Compiling", "Linking", "Writing", "Hash", "Uploading",
                                     "Building", "Leaving", "========================"))
                        or "SUCCESS" in line or "FAILED" in line
                        or "error" in line.lower() or "fatal" in line.lower()):
                    log("[pio] " + line)
                if "SUCCESS" in line:
                    ok = True
            rc = proc.wait()
            ok = ok and rc == 0
            if not ok:
                log("[pio] --- 烧录输出尾部 ---")
                for t in tail:
                    if t:
                        log("[pio] " + t)
        except Exception as exc:
            log("[gui] 烧录出错: %s" % exc)
            ok = False
        UIQ.put(("flash_done", ok, ""))

    def search_esp(self):
        log("[gui] 正在搜索 ESP8266 (UDP 广播) ...")
        threading.Thread(target=self._do_search_esp, daemon=True).start()

    def _do_search_esp(self):
        try:
            ip = bridge.discover_esp(2.0)
        except Exception as exc:
            log("[gui] esp search failed: %s" % exc)
            ip = ""
        UIQ.put(("esp_found", ip, ""))

    def search_city(self):
        q = self.var_city.get().strip()
        if not q:
            return
        log("[gui] 正在搜索城市: %s ..." % q)
        threading.Thread(target=self._do_city_search, args=(q,), daemon=True).start()

    def _do_city_search(self, q):
        try:
            res = bridge.geocode_search(q, 10)
        except Exception as exc:
            log("[gui] city search failed: %s" % exc)
            res = []
        UIQ.put(("city_results", q, res))   # tkinter 不允许子线程直接操作控件

    def _show_city_results(self, q, res):
        self.city_map = {}
        vals = []
        for r in res:
            parts = [r.get("name", "")]
            if r.get("admin1"):
                parts.append(r["admin1"])
            if r.get("country"):
                parts.append(r["country"])
            disp = " · ".join(p for p in parts if p)
            if disp in self.city_map:
                continue
            self.city_map[disp] = {
                "name": r.get("name", q),
                "id": r.get("id"),
                "lat": r.get("lat"),
                "lon": r.get("lon"),
                "en": r.get("en") or "",
            }
            vals.append(disp)
        if not vals:
            log("[gui] 没找到城市: %s" % q)
            messagebox.showinfo("搜索城市", "没有找到「%s」\n试试中文或英文写法（如 上海 / Shanghai）" % q)
            return
        self.cmb_city.configure(values=vals)
        self.cmb_city.set(vals[0])
        self.city_selected()   # 默认选第一个，规范化为简短名称
        log("[gui] 找到 %d 个候选，可点下拉箭头换一个（选好后点「保存并应用」）" % len(vals))

    def city_selected(self, event=None):
        disp = self.cmb_city.get()
        sel = self.city_map.get(disp)
        if sel:
            if isinstance(sel, dict):
                name = sel.get("name") or disp
                cid = sel.get("id")
                cid_s = None
                if cid is not None:
                    cid_s = str(cid)
                elif sel.get("lat") is not None and sel.get("lon") is not None:
                    # OSM 候选（无 id）：把坐标和英文名编码进 city_id，get_location 直接用
                    cid_s = "osm:%.5f,%.5f|%s" % (float(sel["lat"]), float(sel["lon"]),
                                                  sel.get("en") or name)
            else:
                name = sel
                cid_s = None
            self.var_city.set(name)
            self.city_pick = (name, cid_s)
            log("[gui] 已选城市: %s (id=%s)" % (disp, cid_s))

    def toggle_autostart(self):
        want = self.var_autostart.get()
        if set_autostart(want):
            log("[gui] 开机自启: %s" % ("已开启" if want else "已关闭"))
        else:
            self.var_autostart.set(not want)
            messagebox.showerror("错误", "设置开机自启失败")

    def pump(self):
        try:
            while True:
                msg = LOGQ.get_nowait()
                self.txt.configure(state="normal")
                self.txt.insert("end", msg + "\n")
                self.txt.see("end")
                self.txt.configure(state="disabled")
                try:
                    nlines = int(self.txt.index("end-1c").split(".")[0])
                    if nlines > 800:
                        self.txt.configure(state="normal")
                        self.txt.delete("1.0", "%d.0" % (nlines - 500))
                        self.txt.see("end")
                        self.txt.configure(state="disabled")
                except Exception:
                    pass
        except queue.Empty:
            pass
        try:
            while True:
                kind, a, b = UIQ.get_nowait()
                if kind == "city_results":
                    self._show_city_results(a, b)
                elif kind == "esp_found":
                    if a:
                        self.var_esp_ip.set(a)
                        log("[gui] 找到 ESP8266: %s" % a)
                    else:
                        log("[gui] 没找到 ESP8266（确认板子已连上同一 WiFi）")
                elif kind == "host_status":
                    self.var_status.set("● 运行中 · %s · 每 %d 秒推送" % (a, bridge.REFRESH_INTERVAL))
                elif kind == "flash_done":
                    self.btn_flash.configure(state="normal")
                    WORKER["pause"] = False
                    WORKER["reopen"] = True
                    WORKER["push_now"] = True
                    if a:
                        self.var_status.set("● 固件烧录完成，恢复数据推送…")
                        log("[gui] 固件烧录完成，恢复数据推送")
                    else:
                        self.var_status.set("● 固件烧录失败")
                        messagebox.showerror("烧录失败", "固件烧录失败，详见日志（检查串口/驱动是否占用）")
        except queue.Empty:
            pass
        self.root.after(200, self.pump)

    # ---- 自动保存/应用（防抖）----
    def _on_cfg_changed(self, *args):
        self._dirty = True
        if self._auto_job is not None:
            try:
                self.root.after_cancel(self._auto_job)
            except Exception:
                pass
        self._auto_job = self.root.after(self._save_debounce_ms, self._auto_apply)

    def _auto_apply(self):
        self._auto_job = None
        if self._dirty:
            self.save(silent=True)

    def _bind_edit_widgets(self, w):
        cls = w.winfo_class()
        if cls in ("TEntry", "TCombobox", "Entry"):
            w.bind("<Return>", lambda e: self._apply_now(), add="+")
            w.bind("<FocusOut>", lambda e: self._apply_now(), add="+")
        for c in w.winfo_children():
            self._bind_edit_widgets(c)

    def _on_click_anywhere(self, event):
        """点击非输入框位置（输入框外）→ 立即应用待保存的改动。"""
        try:
            if event.widget.winfo_class() in ("TEntry", "TCombobox", "Entry"):
                return
        except Exception:
            pass
        if self._dirty:
            self.root.after(50, self._apply_now)

    def _apply_now(self):
        if not self._dirty:
            return
        if self._auto_job is not None:
            try:
                self.root.after_cancel(self._auto_job)
            except Exception:
                pass
            self._auto_job = None
        self.save(silent=True)

    def _ferr(self, silent, msg):
        if silent:
            log("[gui] 自动保存跳过：%s" % msg)
        else:
            messagebox.showerror("错误", msg)

    def save(self, silent=False):
        try:
            baud = int(self.var_baud.get().strip() or "115200")
        except ValueError:
            self._ferr(silent, "波特率必须是数字")
            return
        if not (300 <= baud <= 2000000):
            self._ferr(silent, "波特率需在 300 ~ 2000000 之间")
            return
        model = self.var_model.get().strip() or "DeepSeek"
        if len(model) > 12:
            self._ferr(silent, "模型名称最多 12 个字符")
            return
        if any(not (32 <= ord(c) < 127) for c in model):
            self._ferr(silent, "模型名称只能用英文/数字等 ASCII 字符（屏幕字库限制）")
            return
        try:
            boot_wait = int(self.var_bootwait.get().strip() or "20")
            if not (0 <= boot_wait <= 60):
                raise ValueError
        except ValueError:
            self._ferr(silent, "开机等待上位机时间需为 0~60 秒的整数（0=不等待）")
            return
        try:
            refresh = int(self.var_refresh.get().strip() or "180")
            if not (60 <= refresh <= 43200):
                raise ValueError
        except ValueError:
            self._ferr(silent, "刷新频率需为 60~43200 秒的整数（默认 180=3 分钟）")
            return
        city = self.var_city.get().strip()
        city_id = ""
        try:
            if self.city_pick and self.city_pick[0] == city and self.city_pick[1] is not None:
                city_id = str(self.city_pick[1])
        except Exception:
            city_id = ""
        cfg = {
            "serial_port": self.var_port.get().strip() or "COM10",
            "baud": baud,
            "deepseek_key": self.var_key.get().strip(),
            "provider": self.var_provider.get().strip() or "DeepSeek 官方",
            "api_base": self.var_api_base.get().strip().rstrip("/"),
            "city": city,
            "city_id": city_id,
            "model": model,
            "italic_model": bool(self.var_italic_model.get()),
            "italic_weather": bool(self.var_italic_weather.get()),
            "flip_vertical": bool(self.var_flip.get()),
            "wifi_control": bool(self.var_wifi_ctl.get()),
            "esp_ip": self.var_esp_ip.get().strip(),
            "wifi_list": [
                {"ssid": vs.get().strip(), "pass": vp.get()}
                for (vs, vp) in self.wifi_vars if vs.get().strip()
            ],
            "boot_wait_sec": boot_wait,
            "refresh_sec": refresh,
        }
        try:
            with open(bridge.CONFIG_PATH, "w", encoding="utf-8") as f:
                json.dump(cfg, f, ensure_ascii=False, indent=2)
        except Exception as exc:
            self._ferr(silent, "保存配置失败: %s" % exc)
            return

        old = dict(bridge.CONFIG)
        bridge.CONFIG.update(cfg)
        # 只按实际影响的字段清缓存：纯显示/通道开关改动不必等两路抓取重来，立即用旧缓存推送生效
        if any(old.get(k) != cfg.get(k) for k in ("deepseek_key", "provider", "api_base")):
            bridge.CACHE["deepseek"] = (0.0, {"amount": None, "unit": None})
        if any(old.get(k) != cfg.get(k) for k in ("city", "city_id")):
            bridge.CACHE["weather"] = (0.0, {"location": None, "days": []})
        WORKER["reopen"] = True
        WORKER["push_now"] = True      # 保存后立刻推送一次（WiFi / 串口都一样）
        self._dirty = False
        if self._auto_job is not None:
            try:
                self.root.after_cancel(self._auto_job)
            except Exception:
                pass
            self._auto_job = None
        if silent:
            log("[gui] 配置已自动保存并应用，重新连接并刷新数据…")
        else:
            log("[gui] 配置已保存，重新连接并刷新数据…")
        self.var_status.set("● 已保存，重新连接中…")


def main():
    if bridge.serial is None:
        print("pyserial not installed. Run: pip install pyserial")
        return

    sys.stdout = _StdoutToLog()
    sys.stderr = _StdoutToLog()

    try:
        bridge.CONFIG = bridge.load_config()
    except SystemExit:
        r = tk.Tk()
        r.withdraw()
        messagebox.showerror(
            "错误", "找不到或无法读取 host/config.json\n请把 config.example.json 复制为 config.json 并填写")
        return
    root = tk.Tk()
    app = App(root)

    t = threading.Thread(target=worker_loop, daemon=True)
    t.start()

    def on_close():
        WORKER["stop"] = True
        root.destroy()

    root.protocol("WM_DELETE_WINDOW", on_close)
    root.after(200, app.pump)
    root.mainloop()


if __name__ == "__main__":
    main()
