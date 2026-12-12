"""Mock ESP32 for app tests: serves app/www and the firmware's HTTP API with the same JSON shape.

Tests drive it through /__set?key=value (state, ratio, stale, calFail, phase, pps, rssi, mode...)
and /__down (simulate the ESP32 vanishing). Not used in demos; it only exists for tests.
Run standalone: python3 tests/mock_esp32.py 8765
"""
import json
import sys
import threading
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

WWW = Path(__file__).resolve().parent.parent / "app" / "www"


class Device:
    def __init__(self):
        self.lock = threading.Lock()
        self.reset()

    def reset(self):
        self.s = dict(state="EMPTY", ratio=1.0, pps=96, rssi=-46, calibrating=False, mode="FALL_GUARD",
                      moved=False, stale=False, calGen=1, calFail=False, calStatus="OK", roomP95=1.29, jitter=0.12, th=[1.6, 2.6, 3.5], sens=1.0,
                      muted=False, test=False, baseline=0.0418, up=754, ch=11, phase=-1)
        self.down = False
        self.calls = []

    def snapshot(self):
        with self.lock:
            d = dict(self.s)
        r = d["ratio"]
        d["amp"] = [min(255, int(20 + (r - 1) * 40 * ((i * 37) % 11) / 10)) for i in range(52)]
        return d


DEV = Device()
COMMAND_KEYS = {"cal", "clear", "test", "mode", "mute", "run", "sens", "moved"}


def coerce(v):
    if v in ("true", "false"):
        return v == "true"
    try:
        return int(v)
    except ValueError:
        try:
            return float(v)
        except ValueError:
            return v


class Handler(SimpleHTTPRequestHandler):
    def __init__(self, *a, **kw):
        super().__init__(*a, directory=str(WWW), **kw)

    def log_message(self, *a):
        pass

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")  # the WebView must never pair an old page with new JS
        super().end_headers()

    def send_json(self, code, body, ctype="application/json"):
        data = body.encode() if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Access-Control-Allow-Origin", "*")  # firmware: server.enableCORS(true)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        u = urlparse(self.path)
        name = u.path.strip("/")
        q = {k: v[0] for k, v in parse_qs(u.query).items()}
        if name == "__set":
            with DEV.lock:
                for k, v in q.items():
                    DEV.s[k] = coerce(v)
            return self.send_json(200, "ok", "text/plain")
        if name == "__down":
            DEV.down = q.get("v", "true") == "true"
            return self.send_json(200, "ok", "text/plain")
        if name == "__reset":
            DEV.reset()
            return self.send_json(200, "ok", "text/plain")
        if name == "__calls":
            return self.send_json(200, json.dumps(DEV.calls))
        if DEV.down and name in COMMAND_KEYS | {"state"}:
            self.close_connection = True
            return  # no response: like an unreachable device
        if name == "state":
            return self.send_json(200, json.dumps(DEV.snapshot()))
        if name in COMMAND_KEYS:
            DEV.calls.append(name + (("?" + u.query) if u.query else ""))
            with DEV.lock:
                s = DEV.s
                # same guard as the firmware: these must not wipe a real alert
                if name in ("cal", "run", "mode", "test") and s["state"] == "FALL_ALERT":
                    return self.send_json(409, "clear the alert first", "text/plain")
                if name == "clear":
                    s.update(state="EMPTY", test=False)
                elif name == "test":
                    s.update(state="FALL_ALERT", test=True)
                elif name == "mode":
                    s["mode"] = "SECURITY" if s["mode"] == "FALL_GUARD" else "FALL_GUARD"
                elif name == "moved":
                    s["moved"] = True
                elif name == "mute":
                    s["muted"] = not s["muted"]
                elif name == "sens":
                    s["sens"] = max(0.3, min(5.0, float(q.get("v", 1))))
                elif name in ("cal", "run"):
                    s["calibrating"] = True
            return self.send_json(200, "ok", "text/plain")
        return super().do_GET()


def serve(port):
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


if __name__ == "__main__":
    serve(int(sys.argv[1]) if len(sys.argv) > 1 else 8765)
    print("mock ESP32 on", sys.argv[1] if len(sys.argv) > 1 else 8765)
    threading.Event().wait()
