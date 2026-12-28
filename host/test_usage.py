import json, urllib.request, urllib.error, os

BASE = os.path.dirname(os.path.abspath(__file__))
cfg = json.load(open(os.path.join(BASE, "config.json"), encoding="utf-8"))
token = cfg.get("chatgpt_token", "")

url = "https://chatgpt.com/backend-api/wham/usage"
headers = {
    "Authorization": "Bearer " + token,
    "Accept": "application/json",
}
req = urllib.request.Request(url, headers=headers, method="GET")
try:
    with urllib.request.urlopen(req, timeout=25) as r:
        body = r.read().decode("utf-8")
        print("STATUS", r.status)
        print(json.dumps(json.loads(body), indent=2, ensure_ascii=False)[:6000])
except urllib.error.HTTPError as e:
    print("HTTPError", e.code)
    print(e.read().decode("utf-8", errors="replace")[:2000])
except Exception as e:
    print("ERR", type(e).__name__, e)
