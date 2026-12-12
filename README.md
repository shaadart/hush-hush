<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/logo-graphite.png">
    <img src="docs/logo-paper.png" alt="" width="96">
  </picture>
</p>

# Hush Hush

### See a room without a camera.

<img src="docs/screenshots/motion.png" alt="CSI Radar monitoring screen showing Someone is moving, a ratio of 3.66x, jitter of 0.52, and a blue 52-subcarrier Wi-Fi waterfall." width="100%">

A person walks down a dark hallway. An older parent slips beside a bed at two in the morning. Cameras do not belong in those rooms, and wearables sit on the nightstand charging.

Radio waves are already there. Every Wi-Fi packet crossing a room bends around water and bone. Hush Hush puts one ESP32 across from an Android phone, pings it roughly a hundred times a second, and listens to how 52 subcarriers shift when a body steps between them.

## Breadboard layout

The LCD shows the mode, live Wi-Fi CSI ratio and room state. The phone dashboard still works without the LCD. The layout uses a 5 V **active-low** relay module with a transistor interface. Leave the lamp disconnected until you pass an unloaded relay test. This layout has been checked in software and still needs a bench test.

---

## First, it learns the empty room

<img src="docs/screenshots/connect.png" alt="The connect screen: SEE WITHOUT A CAMERA. Wi-Fi bends around a body. This phone listens to how. An input field holds the ESP32 address above Start monitoring." width="100%">

Set the phone flat on a table and place the ESP32 30 to 60 cm away. The phone is the transmitter, so picking it up reads as motion. Clear the gap, tap **Calibrate**, and step back.

You get five seconds to walk away, followed by eight seconds of measurement (about 800 packets). The firmware splits that recording in half: it learns empty-room channel shapes on the first half and scores the second half out of sample, the exact way live sensing runs. If someone walked through, the halves disagree (`p95 > 2.0`), the verdict reads **BUSY**, and the ESP32 retries on its own up to twice.

In a crowded venue, calibrate with the crowd already around you. The room outside the gap becomes the baseline, and only movement inside the link stands out. Once the zone stays empty and still for ten seconds, the templates follow slow drift (a moved chair, an open door, warm air) with a 20-second time constant.

## Then the air becomes visible

<img src="docs/screenshots/zone.png" alt="Activity over baseline plotted against dashed presence, motion, and fall spike lines, above a diagram of the Fresnel sensing zone between phone and ESP32." width="100%">

The screen speaks in two voices. Plain serif tells you what is happening: *The room is still.* *Someone is here.* *Someone is moving.* Monospace blue underneath shows the raw numbers: ratio, 1-second jitter, packets per second, and RSSI.

The waterfall plots all 52 LLTF data subcarriers scrolling left to right; darker blue ink marks a larger departure from the empty room. Below it, the activity curve tracks your score against the room's presence, motion, and fall lines, and the ellipse between **PHONE** and **ESP32** expands as the link is disturbed.

## A fall is a spike followed by silence

<img src="docs/screenshots/fall.png" alt="Full-screen steady red alert reading FALL DETECTED. They moved suddenly, then stopped. Go to them. Ratio 4.62x, uptime 12 min, with an I'm OK button." width="100%">

A crowded room crosses a high signal threshold all day. Alarming on height alone turns a fall detector into a false-alarm machine.

The state machine (`include/fsm.h`, 10 Hz) looks for a different signature: big movement in the zone (high jitter at a high level) followed within 2.5 seconds by a body lying still inside the link (level near the fall line, low average jitter for five full seconds). In the guided demo test a body frozen in the gap read 5.3×, someone sitting beside it 2.5×. Busy activity that suddenly quiets down fails the level check because nobody remained in the gap. A data dropout cancels any fall in progress so a frozen number can never fake stillness. Tapping the phone blocks new spikes for five seconds, while a fall already counting keeps going.

The phone is the transmitter, so picking it up and setting it down changes the whole channel: a sudden jump, then a new still plateau. That looks exactly like a fall, and it caused one measured false alarm. The app now watches the phone's own accelerometer. A lift or a tilt over 8° sends `/moved`, which drops any fall in progress and asks you to calibrate again. One limit remains: on a single short link, a person who stops and stays still *inside* the gap right after moving looks like a body lying there. In the demo, only your arm goes into the gap.

When an alert fires, the phone turns steady deep red, sounds a siren, vibrates, and triggers the ESP32 speaker. Every other command (`cal`, `run`, `mode`, `test`) returns HTTP `409` until someone taps **I'm OK** or presses the board button.

## It tells you when to trust it

<img src="docs/screenshots/health.png" alt="Health and Timeline sections listing stream packet rate, signal strength, learned room thresholds, background calm, speaker status, and timestamped events." width="100%">

Radio links fail quietly if you let them. The **Health** list checks five things continuously: packet rate (healthy at 40+ packets/s), link strength in dBm, calibration noise and room-adapted thresholds, sustained drift, and whether the ESP32 speaker is armed. Below it, the **Timeline** keeps the last 40 transitions with timestamps.

## Paper by day, Graphite by night

<img src="docs/screenshots/paper.png" alt="Live motion screen in the warm light Paper theme." width="49%">&nbsp;<img src="docs/screenshots/graphite.png" alt="The exact same live motion screen in the dark Graphite theme." width="49%">

The interface follows your system theme automatically. Newsreader, IBM Plex Mono, and Geist Pixel are bundled inside the Android app, so nothing loads from the internet. If you do not install the APK, open `http://<esp32-ip>/` in any browser on the same hotspot to get the exact same dashboard served straight from the ESP32's flash.

---

## Start

1. Turn on your Android phone's **2.4 GHz** hotspot with **WPA2**. Put its name and password in `include/secrets.h` (copied from `include/secrets.h.example`).
2. Flash the ESP32 and power it from a USB power bank or cable. Set the phone and ESP32 on a table, **30 to 60 cm apart**.
3. Install `CSI-Radar.apk` on the phone (or open `http://<esp32-ip>/` in a browser). Enter the ESP32 IP from the hotspot device list (`csi-radar`) or the serial `# DASHBOARD:` line, tap **Start monitoring**, and allow **Nearby devices**.
4. **Lay the phone flat and leave it untouched.**
5. Clear the space between the two devices, tap **Calibrate**, and step back for 13 seconds.
6. Test it: pass a hand through the gap for presence and motion; drop quickly through the gap and hold still for five seconds to trigger a fall alert. Tap **Test alarm** to verify the siren and speaker path with a clear self-test label.

## Why plain variance fails, and how the codebook fixes it

Early hardware captures showed a surprise: the phone hotspot switches transmit antennas and chains from packet to packet. That jumps the raw CSI between four and eight distinct channel shapes even in an empty room. A plain sliding standard deviation stayed nearly flat (`1.0–1.3×`) while a person walked right across the link.

Instead of measuring variance around one mean, `include/csi_dsp.h` normalizes the 52 LLTF data subcarriers by packet mean (stripping AGC gain jumps) and runs k-means during calibration to learn an **8-template codebook** of empty-room shapes. Live packets are scored by L1 distance to their nearest template, averaged over 40 packets, and divided by the empty-room baseline. On the same hardware recordings, movement rose to `3–6×`, and 1-second jitter separated stillness (`0.12–0.24`) from motion (`0.35–0.70`).

Room thresholds adapt automatically from the held-out calibration noise (`p95` and median 1-second jitter), bounded between the lab defaults (`1.6×` presence, `2.6×` motion, `3.5×` fall, `0.32` moving jitter, `0.22` still jitter) and `1.5×` those defaults so a restless calibration can never leave the radar deaf.

## Measured on real hardware

The exact C++ DSP and state machine that flash to the ESP32 also compile on a laptop and replay recorded raw CSI captures (`tests/data/`).

| Recording or test | Packets / cases | Result |
|---|---|---|
| Quiet room (`still.log`) | 4,640 packets | `97.4%` EMPTY, `0` alerts, `0` candidates, `2.1` changes/min |
| Busy session (`busy.log`) | 21,903 packets | `50.1%` PRESENCE, `25.8%` MOTION, `0` false fall alerts |
| Guided demo (`guided_demo.log`) | 9 timed phases | `76%` MOTION walking through gap, `100%` during drop, first fall alert in frozen phase |
| Synthetic rooms (noise `±2`/`±4`, gain `0.6×`/`1.4×`) | 4 distorted rooms | `100.0%` EMPTY, `0` alerts |
| Busy calibration holdout | Movement during cal | Flagged `CAL_BUSY` (`p95 = 2.95`), thresholds capped safely |
| State machine unit suite (`tests/fsm_test.cpp`) | 14 scenarios | All pass: isolated fall alerts in `5.8–5.9 s`; busy-then-silence, dropouts, taps, flapping handled |
| Phone WebView E2E (`tests/app_e2e.py`) | 41 checks | Real Android WebView against `tests/mock_esp32.py` via `adb reverse` |

## Where it stops

- **One link, one antenna.** It senses the Fresnel zone between the phone and the ESP32. It cannot map an entire house.
- **Stillness during calibration.** A person sitting completely still inside the gap during calibration becomes part of the empty-room baseline. Clear the gap before calibrating.
- **Single-room tuning.** Default thresholds come from recordings in one room and scale up to `1.5×` for noisier rooms.
- **Research prototype.** This is a working sensing prototype, and it has no medical certification. Multi-person counting and pose reconstruction (as in [ruvnet/RuView](https://github.com/ruvnet/RuView)) require multiple ESP32-S3 nodes and trained models.

---

<details>
<summary><b>Build and flash</b></summary>

Firmware (PlatformIO; `tools/embed.py` regenerates `include/dashboard.h` from `app/www` before every build):

```sh
cp include/secrets.h.example include/secrets.h   # set WIFI_SSID and WIFI_PASS
pio run -t upload
```

Android app (Capacitor + Gradle, requires JDK 21+):

```sh
cd app && npm install && npx cap sync android && cd android
JAVA_HOME=/usr/lib/jvm/java-27-openjdk ./gradlew assembleDebug
```

Live serial graph on a laptop (921600 baud):

```sh
uv run plot.py /dev/ttyUSB0
```

</details>

<details>
<summary><b>Test suite</b></summary>

Run all host C++ tests, the PlatformIO firmware build, and (when a phone is attached via ADB) the 41-check WebView E2E suite:

```sh
tests/run_all.sh
```

Run the live hardware preflight check from inside the app on the phone:

```sh
uv run --with playwright python -I tests/preflight.py
```

| File | What it checks |
|---|---|
| `tests/fsm_test.cpp` | 14 scenarios: empty room, busy-then-silence, 40 s heavy motion, isolated fall, recovery, latch/clear, quiet window, security mode, tap-during-fall, dropout, hysteresis/dwell, stand-beside-gap, demo fall, test alarm |
| `tests/replay_test.cpp` | Exact firmware `dsp::Radar` + `Fsm` replayed on `still.log`, `busy.log`, `guided_demo.log`, 4 synthetic noisy/scaled rooms, busy calibration, and drift tracking |
| `tests/app_e2e.py` | 41 checks in the Android WebView against `tests/mock_esp32.py`: all states, real and test alarms, HTTP 409 guard, stale stream, calibration verdicts, guided test, controls, reconnect, light/dark themes, layout bounds, zero JS errors |
| `tests/preflight.py` | Live demo-day verification from the phone app: permissions, ESP32 reachability, packet rate, signal, calibration verdict, clear alert state |

</details>

<details>
<summary><b>Optional hardware wiring</b></summary>

Everything works with a bare ESP32 and nothing attached. Optional peripherals map to these pins:

| Part | ESP32 GPIO | Notes |
|---|---|---|
| 16×2 I²C LCD | 21 SDA, 22 SCL | 5 V backpack through a bidirectional I²C level shifter |
| Passive piezo | 25 | 3.3 V piezo through 220 Ω to GND |
| Green / Yellow / Red LED | 32 / 33 / 26 | Each through a 220 Ω resistor to GND |
| Relay module | 27 | NPN interface to active-low IN. External 5 V supply. Opens after 10 s empty or on loss of CSI |
| Calibrate / clear alert | 14 (or BOOT / 0) | Active low to GND |
| Mode switch | 13 | Open = Fall Guard; GND = Security (app Mode button toggles it too) |

</details>

<details>
<summary><b>Related work and credits</b></summary>

- Built on Espressif's Wi-Fi CSI API ([espressif/esp-csi](https://github.com/espressif/esp-csi)).
- LCD driver [hd44780](https://github.com/duinoWitchery/hd44780) by Bill Perry (GPLv3).
- Related projects: [ESPectre](https://github.com/francescopace/espectre) and [ruvnet/RuView](https://github.com/ruvnet/RuView).
- Visual identity (Paper and Graphite themes, hairlines, two voices) follows [You vs. You](https://github.com/shaadart/you-vs.-you).
- Bundled fonts: Newsreader, IBM Plex Mono, and Geist Pixel (SIL OFL 1.1; licenses in `app/www/fonts/`).

</details>
