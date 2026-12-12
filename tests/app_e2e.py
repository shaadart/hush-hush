"""End-to-end tests of the CSI Radar app running in the REAL Android WebView on the phone.

The phone reaches a mock ESP32 on this laptop through `adb reverse`; Playwright drives the app over
Chrome DevTools (debug build). Every state, the alarm path, connection loss, calibration verdicts,
the ESP32-served mode, both colour themes, and layout overflow are checked.

Run:  uv run --with playwright python -I tests/app_e2e.py
Needs: phone on adb (ANDROID_SERIAL), debug APK installed. Restores the real ESP32 address after.
"""
import os
import re
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mock_esp32  # noqa: E402
from playwright.sync_api import sync_playwright  # noqa: E402

PKG = "io.github.shaadart.csiradar"
PORT = 8765
REAL_ADDR = os.environ.get("ESP32_ADDR", "192.168.216.242")
MOCK = f"127.0.0.1:{PORT}"
results = []


def adb(*a):
    return subprocess.run(["adb", *a], capture_output=True, text=True, check=False).stdout


def mock(path):
    urllib.request.urlopen(f"http://{MOCK}/{path}", timeout=3).read()


def check(name, cond, detail=""):
    results.append((name, bool(cond)))
    print(("PASS " if cond else "FAIL ") + name + (f"  [{detail}]" if detail and not cond else ""))


def wait_for(page, js, timeout=6000):
    try:
        page.wait_for_function(js, timeout=timeout)
        return True
    except Exception:
        return False


def text(page, sel):
    return page.eval_on_selector(sel, "e => e.textContent")


def visible(page, sel):
    return page.eval_on_selector(sel, "e => !e.hidden && e.offsetParent !== null")


def main():
    mock_esp32.serve(PORT)
    adb("reverse", f"tcp:{PORT}", f"tcp:{PORT}")
    adb("shell", "am", "force-stop", PKG)
    adb("shell", "am", "start", "-n", f"{PKG}/.MainActivity")
    time.sleep(3)
    sock = sorted(set(re.findall(r"webview_devtools_remote_\d+", adb("shell", "cat", "/proc/net/unix"))))
    assert sock, "no WebView devtools socket: is the debug APK running?"
    adb("forward", "tcp:9333", f"localabstract:{sock[-1]}")

    with sync_playwright() as p:
        browser = p.chromium.connect_over_cdp("http://127.0.0.1:9333")
        page = next(pg for c in browser.contexts for pg in c.pages if "localhost" in pg.url)
        errors = []
        page.on("console", lambda m: m.type == "error" and errors.append(m.text))
        page.on("pageerror", lambda e: errors.append(str(e)))
        page.on("dialog", lambda d: d.accept())
        page.reload()
        page.wait_for_selector("#go")

        # --- connect screen ---
        check("connect screen shown on launch", visible(page, "#connect"))
        page.fill("#addr", "not an address!")
        page.click("#go")
        check("invalid address rejected", "type the ESP32 address" in text(page, "#connErr"))
        page.fill("#addr", "127.0.0.1:9")  # nothing listens there
        t = time.time()
        page.click("#go")
        ok = wait_for(page, "document.getElementById('connErr').textContent.includes('no answer')", 5000)
        check("unreachable address fails fast (<5 s) with a hint", ok, f"{time.time() - t:.1f}s")

        mock("__reset")
        page.fill("#addr", MOCK)
        page.click("#go")
        check("connects to ESP32 and opens monitor", wait_for(page, "!document.getElementById('monitor').hidden"))
        check("live pill turns on", wait_for(page, "document.getElementById('pill').classList.contains('live')"))

        # --- every state renders in both voices ---
        cases = [("EMPTY", 1.0, "The room is still."), ("PRESENCE", 2.0, "Someone is here."),
                 ("MOTION", 3.2, "Someone is moving."), ("FALL_CANDIDATE", 1.4, "Did they fall?")]
        for st, r, say in cases:
            mock(f"__set?state={st}&ratio={r}")
            ok = wait_for(page, f"document.getElementById('say').textContent === {say!r}")
            check(f"state {st} -> '{say}'", ok, text(page, "#say"))
            check(f"state {st} readout shows ratio", f"{r:.2f}" in text(page, "#readout"))
        check("timeline logged state changes", int(text(page, "#evCount")) >= 3)

        # --- four screens: Live / Signal / Log / Setup ---
        page.click("#t-live")
        shown = lambda: page.evaluate("['p-live','p-signal','p-log','p-setup'].filter(id => getComputedStyle(document.getElementById(id)).display !== 'none')")
        check("phone shows one screen at a time (Live)", shown() == ["p-live"], str(shown()))
        check("Log tab shows unread count", visible(page, "#b-log"), text(page, "#b-log"))
        page.click("#t-log")
        check("Log screen opens and clears the badge", shown() == ["p-log"] and page.eval_on_selector("#b-log", "e => e.hidden"))
        page.click("#t-signal")
        check("Signal screen draws the heatmap at device resolution",
              wait_for(page, "document.getElementById('wf').width >= document.getElementById('wf').clientWidth"), str(shown()))
        page.focus("#t-signal"); page.keyboard.press("ArrowRight")
        check("arrow keys move between tabs", page.evaluate("document.getElementById('monitor').dataset.tab") == "log")
        mock("__set?state=PRESENCE&ratio=2.0")
        check("Live tab dot shows activity while on another screen",
              wait_for(page, "document.getElementById('b-live').classList.contains('on')"))
        page.click("#t-setup")
        check("Setup screen holds the controls", shown() == ["p-setup"] and visible(page, "#testBtn"))
        page.click("#t-live")
        check("heatmap draws 52 subcarriers", "52" in text(page, "#nsub"))

        # --- real fall alarm, 409 guard, clear ---
        mock("__set?state=FALL_ALERT&ratio=1.5")
        check("fall alarm overlay appears", wait_for(page, "!document.getElementById('alarm').hidden"))
        check("alarm says FALL DETECTED", "FALL DETECTED" in text(page, "#alarmTitle"))
        page.evaluate("cmd('cal')")  # a second device trying to calibrate during an alert
        check("calibrate refused during a real alert (409)",
              wait_for(page, "[...document.querySelectorAll('#timeline .t')].some(e => e.textContent.includes('Clear the alert first'))"))
        page.click("#alarm .cta")
        check("I'm OK clears the alarm", wait_for(page, "document.getElementById('alarm').hidden"))

        # --- test alarm is labelled as a test ---
        page.click("#t-setup")
        page.click("#testBtn")  # confirm() auto-accepted
        check("test alarm shows TEST ALARM", wait_for(page, "document.getElementById('alarmTitle').textContent.includes('TEST')"))
        check("test alarm says it is not a detection", "not a detection" in text(page, "#alarmSub"))
        page.click("#alarm .cta")
        wait_for(page, "document.getElementById('alarm').hidden")

        # --- signal loss, calibration verdicts, guided test, mode/mute ---
        mock("__set?state=EMPTY&stale=true")
        check("no CSI shows 'No signal.'", wait_for(page, "document.getElementById('say').textContent === 'No signal.'"))
        mock("__set?stale=false&calStatus=BUSY&roomP95=2.4&calGen=2")
        check("busy calibration warns to recalibrate",
              wait_for(page, "document.getElementById('health').textContent.includes('Someone moved while calibrating')"))
        mock("__set?calStatus=OK&calFail=true")
        check("failed calibration shown in health",
              wait_for(page, "document.getElementById('health').textContent.includes('Calibration failed')"))
        mock("__set?calFail=false&phase=2")
        check("guided test bar shows instruction",
              wait_for(page, "!document.getElementById('guide').hidden && document.getElementById('guideText').textContent.includes('Wave your hand')"))
        mock("__set?phase=9")
        check("guided test bar hides when done", wait_for(page, "document.getElementById('guide').hidden"))
        page.click("#modeBtn")
        check("mode toggles to security", wait_for(page, "document.getElementById('modeBtn').textContent.includes('security')"))
        page.click("#modeBtn")
        page.click("#muteBtn")
        check("mute toggles", wait_for(page, "document.getElementById('muteBtn').textContent.includes('Unmute')"))
        page.click("#muteBtn")
        page.fill("#sens", "2")
        page.dispatch_event("#sens", "change")
        time.sleep(0.6)
        check("sensitivity slider reaches the device", any(c.startswith("sens?v=0.50") for c in mock_esp32.DEV.calls),
              str(mock_esp32.DEV.calls[-3:]))

        # --- phone accelerometer: lifting the phone tells the ESP32 ---
        page.evaluate("""window.dispatchEvent(Object.assign(new Event('devicemotion'), {accelerationIncludingGravity: {x: 0, y: 0, z: 9.81}}));
            window.dispatchEvent(Object.assign(new Event('devicemotion'), {accelerationIncludingGravity: {x: 0, y: 6.9, z: 6.9}}));""")
        time.sleep(0.8)
        check("phone tilt reported to the ESP32 (/moved)", "moved" in mock_esp32.DEV.calls, str(mock_esp32.DEV.calls[-3:]))
        check("phone moved shown in health",
              wait_for(page, "document.getElementById('health').textContent.includes('The phone moved')"))
        mock("__set?moved=false")

        # --- connection loss and recovery ---
        mock("__down?v=true")
        check("pill goes offline when ESP32 vanishes", wait_for(page, "!document.getElementById('pill').classList.contains('live')", 5000))
        mock("__down?v=false")
        check("pill recovers when ESP32 returns", wait_for(page, "document.getElementById('pill').classList.contains('live')", 5000))

        # --- desktop: all four screens at once as a console, no tab bar ---
        page.set_viewport_size({"width": 1366, "height": 860})
        time.sleep(0.6)
        check("desktop shows all four screens at once", shown() == ["p-live", "p-signal", "p-log", "p-setup"], str(shown()))
        check("desktop hides the tab bar", page.evaluate("getComputedStyle(document.getElementById('tabs')).display") == "none")
        check("desktop: Live and Setup side by side",
              page.evaluate("document.getElementById('p-setup').getBoundingClientRect().left > document.getElementById('p-live').getBoundingClientRect().right"))
        check("desktop: no horizontal overflow", page.evaluate("document.documentElement.scrollWidth <= innerWidth"))
        page.screenshot(path="/tmp/csi_desktop.png")
        page.set_viewport_size({"width": 412, "height": 915})
        time.sleep(0.4)

        # --- themes and layout on this phone ---
        for scheme in ("light", "dark"):
            page.emulate_media(color_scheme=scheme)
            time.sleep(0.4)
            bg = page.evaluate("getComputedStyle(document.body).backgroundColor")
            over = page.evaluate("document.documentElement.scrollWidth - window.innerWidth")
            check(f"{scheme} theme applies", bg in ("rgb(243, 240, 233)", "rgb(17, 17, 16)"), bg)
            check(f"{scheme}: no horizontal overflow", over <= 0, f"{over}px")
        page.emulate_media(color_scheme=None)
        small = page.evaluate("""[...document.querySelectorAll('body *')].filter(e => e.offsetParent && e.childNodes.length
            && [...e.childNodes].some(n => n.nodeType === 3 && n.textContent.trim())
            && parseFloat(getComputedStyle(e).fontSize) < 11).map(e => e.tagName + '.' + e.className).slice(0, 5)""")
        check("no visible text under 11px", not small, str(small))

        # --- switching ESP32 resets state ---
        page.click("#addrBtn")
        check("switching device returns to connect screen", visible(page, "#connect"))
        check("switching device clears the timeline", text(page, "#evCount") == "0")
        page.fill("#addr", MOCK)
        page.click("#go")
        wait_for(page, "!document.getElementById('monitor').hidden")

        # --- ESP32-served mode (same page, no address field) ---
        cdp = page.context.new_cdp_session(page)
        cdp.send("Network.clearBrowserCache")  # earlier runs cached older pages from the mock
        page.goto(f"http://{MOCK}/")
        check("ESP32-served page hides the address field", page.eval_on_selector(".field", "e => e.hidden"))
        page.click("#go")
        check("ESP32-served page goes live", wait_for(page, "document.getElementById('pill').classList.contains('live')"))

        # network failures provoked on purpose above (port 9, 409, ESP32 down) are logged by the
        # browser as "Failed to load resource"; anything else is a real script error
        js = [e for e in errors if not e.startswith("Failed to load resource")]
        check("no JavaScript errors", not js, str(js[:3]))

        # restore the real app and address for the demo
        page.goto("http://localhost/")
        page.evaluate(f"localStorage.setItem('addr', {REAL_ADDR!r})")
        page.reload()
        browser.close()

    adb("forward", "--remove", "tcp:9333")
    adb("reverse", "--remove", f"tcp:{PORT}")
    failed = [n for n, ok in results if not ok]
    print(f"\n{len(results) - len(failed)}/{len(results)} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
