import serial, time, json, sys

ser = serial.Serial('COM10', 115200, timeout=1)

# 复位到运行态：DTR 低(GPIO0 高=正常启动)，RTS 脉冲复位
ser.setDTR(False)
ser.setRTS(True)
time.sleep(0.15)
ser.setRTS(False)
time.sleep(2.0)

now = int(time.time())
sample = {
    "ok": True,
    "ts": now,
    "deepseek": {"amount": "86.23", "unit": "CNY"},
    "chatgpt": {
        "five_hour_remaining": "45",
        "weekly_remaining": "12",
        "five_hour_reset": str(now + 300),
        "weekly_reset": str(now + 10080 * 60),
    },
}
line = json.dumps(sample) + "\n"
ser.write(line.encode())
ser.flush()
print("WROTE:", line.strip())

deadline = time.time() + 8
while time.time() < deadline:
    n = ser.in_waiting
    if n:
        data = ser.read(n)
        txt = "".join(chr(b) if 32 <= b < 127 else ("\n" if b == 10 else "") for b in data)
        if txt.strip():
            sys.stdout.write(txt)
            sys.stdout.flush()
    else:
        time.sleep(0.05)
ser.close()
