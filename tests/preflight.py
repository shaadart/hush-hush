"""Demo-day preflight: checks the REAL setup from inside the app on the phone, then prints a verdict.

Run 2 minutes before presenting (phone on USB, app open, ESP32 powered, hotspot on):
    uv run --with playwright python -I tests/preflight.py [esp32-ip]
"""
import re
import subprocess
import sys
import time

from playwright.sync_api import sync_playwright

PKG = "io.github.shaadart.csiradar"
results = []


def adb(*a):
    return subprocess.run(["adb", *a], capture_output=True, text=True, check=False).stdout


def check(name, ok, fix=""):
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else f"\n     fix: {fix}"))


def main():
    check("phone connected over adb", "device" in adb("get-state"), "plug the phone in, allow USB debugging")
    check("CSI Radar app installed", PKG in adb("shell", "pm", "list", "packages", PKG), "adb install -r CSI-Radar.apk")
    perm = adb("shell", "dumpsys", "package", PKG)
    check("Nearby devices permission granted", "ACCESS_LOCAL_NETWORK: granted=true" in perm,
          "Settings > Apps > CSI Radar > Permissions > Nearby devices > Allow")
    adb("shell", "am", "start", "-n", f"{PKG}/.MainActivity")
    time.sleep(2.5)
    sock = sorted(set(re.findall(r"webview_devtools_remote_\d+", adb("shell", "cat", "/proc/net/unix"))))
    if not sock:
        check("app WebView reachable", False, "open the app on the phone")
        return
    adb("forward", "tcp:9334", f"localabstract:{sock[-1]}")
    with sync_playwright() as p:
        b = p.chromium.connect_over_cdp("http://127.0.0.1:9334")
        page = next(pg for c in b.contexts for pg in c.pages if "localhost" in pg.url)
        ip = sys.argv[1] if len(sys.argv) > 1 else page.evaluate("localStorage.getItem('addr')") or "192.168.216.242"
        print(f"     ESP32 address: {ip}")
        samples = []
        for _ in range(10):  # 5 s of samples, fetched by the app itself over the hotspot
            s = page.evaluate("""ip => { const c = new AbortController(); setTimeout(() => c.abort(), 1500);
                return fetch('http://' + ip + '/state', {signal: c.signal}).then(r => r.json()).catch(e => null) }""", ip)
            if s:
                samples.append(s)
            time.sleep(0.5)
        b.close()
    adb("forward", "--remove", "tcp:9334")
    check("phone reaches the ESP32 over the hotspot", len(samples) >= 8,
          "hotspot 2.4 GHz on? ESP32 powered? correct IP (hotspot device list: csi-radar)?")
    if not samples:
        return
    s = samples[-1]
    pps = sorted(x["pps"] for x in samples)[len(samples) // 2]
    check(f"CSI stream healthy ({pps} packets/s)", pps >= 40, "move phone closer; keep phone screen on; hotspot 2.4 GHz")
    check(f"signal strong ({s['rssi']} dBm)", s["rssi"] > -75, "phone and ESP32 30-60 cm apart")
    check("CSI is flowing (not stale)", not s["stale"], "ESP32 lost the hotspot: power-cycle the ESP32")
    check("calibrated", s["baseline"] > 0 and not s["calFail"], "clear the gap, tap Calibrate")
    check(f"calibration clean (room noise {s.get('roomP95', 0):.2f})", s.get("calStatus") == "OK",
          "someone moved during calibration: clear the gap, tap Calibrate again")
    check("no alarm latched", s["state"] != "FALL_ALERT", "tap I'm OK in the app")
    check("Fall Guard mode", s["mode"] == "FALL_GUARD", "tap Mode in the app (Security beeps on every motion)")
    empty = sum(x["state"] == "EMPTY" for x in samples) / len(samples)
    print(f"     zone read EMPTY {empty * 100:.0f}% of the last 5 s (should be high if nobody is in the gap)")


if __name__ == "__main__":
    main()
    print("\nREADY FOR DEMO" if results and all(results) else "\nNOT READY: fix the FAIL lines above")
