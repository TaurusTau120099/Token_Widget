import serial, time, sys

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM10"
BAUD = int(sys.argv[2]) if len(sys.argv) > 2 else 115200
DURATION = float(sys.argv[3]) if len(sys.argv) > 3 else 70.0
LOGPATH = sys.argv[4] if len(sys.argv) > 4 else "capture.log"

ser = serial.Serial(PORT, BAUD, timeout=1)

# 尽力复位板子（NodeMCU：RTS 控制 RST，DTR 保持低使 GPIO0 高电平=正常启动）
try:
    ser.setDTR(False)
    ser.setRTS(True)
    time.sleep(0.15)
    ser.setRTS(False)
except Exception as e:
    print("[reset skipped]", e)

with open(LOGPATH, "wb") as f:
    deadline = time.time() + DURATION
    while time.time() < deadline:
        n = ser.in_waiting
        if n:
            data = ser.read(n)
            f.write(data)
            f.flush()
            # 控制台只打印可打印 ASCII（避免 GBK 编码崩溃），保留换行
            txt = "".join(
                chr(b) if 32 <= b < 127 else ("\n" if b == 10 else "")
                for b in data
            )
            if txt.strip():
                sys.stdout.write(txt)
                sys.stdout.flush()
        else:
            time.sleep(0.05)

ser.close()
print("\n[done] log saved to", LOGPATH)
