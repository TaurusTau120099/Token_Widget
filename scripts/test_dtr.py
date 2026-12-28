import serial, time, json

PORT = 'COM10'
BAUD = 115200

def ascii_only(b):
    return ''.join(chr(x) if 32 <= x < 127 else ('\n' if x == 10 else '') for x in b)

def read_for(ser, secs):
    out = b''
    t = time.time()
    while time.time() - t < secs:
        n = ser.in_waiting
        if n:
            out += ser.read(n)
        else:
            time.sleep(0.02)
    return out

sample = {
    "ok": True,
    "ts": int(time.time()),
    "model": "DeepSeek",
    "deepseek": {"amount": "53.90", "unit": "CNY"},
    "weather": {"location": "Shanghai", "days": [
        {"date": "12-27", "cond": "Sun", "max": "4", "min": "-3"},
        {"date": "12-28", "cond": "Clr", "max": "9", "min": "-1"},
        {"date": "12-29", "cond": "Cld", "max": "10", "min": "0"}]},
}
line = (json.dumps(sample) + '\n').encode()
print("json len:", len(line))

# --- Test A: open with pyserial defaults (what host does now) ---
ser = serial.Serial(PORT, BAUD, timeout=1)
print("A: dtr=%s rts=%s" % (ser.dtr, ser.rts))
time.sleep(0.3)
ser.write(line); ser.flush()
resp = read_for(ser, 2.0)
print("A: resp:", "".join(ascii_only(resp)).strip()[-80:] or "(nothing)")
ser.close()

time.sleep(0.5)

# --- Test B: explicitly release reset (dtr=False, rts=False) ---
ser = serial.Serial(PORT, BAUD, timeout=1)
ser.dtr = False
ser.rts = False
print("B: dtr=%s rts=%s" % (ser.dtr, ser.rts))
time.sleep(1.5)   # let chip boot if it was held in reset
ser.write(line); ser.flush()
resp = read_for(ser, 2.0)
print("B: resp:", "".join(ascii_only(resp)).strip()[-80:] or "(nothing)")
ser.close()
