// ESP32 Wi-Fi CSI Radar: presence / motion / fall detection from Wi-Fi Channel State Information.
// Core 0: Wi-Fi driver + CSI callback -> queue. Core 1 (loop): DSP, FSM, peripherals.
#include <Arduino.h>
#include <WiFi.h>
#include "esp_wifi.h"
#include "ping/ping_sock.h"
#include <WebServer.h>
#include <Wire.h>
#include <hd44780.h>
#include <hd44780ioClass/hd44780_I2Cexp.h>
#include "secrets.h"
#include "dashboard.h"
#include "fsm.h"
#include "panel.h"
#include "csi_dsp.h"

// Pins (report section 6, "Proposed ESP32" column). Unconnected parts are harmless.
constexpr int PIN_LED_GREEN = 32, PIN_LED_YELLOW = 33, PIN_LED_RED = 26;
constexpr int PIN_BUZZER = 25, PIN_RELAY = 27;
constexpr int PIN_CAL_BTN = 14;   // to GND; on-board BOOT button (GPIO0) does the same
constexpr int PIN_BOOT_BTN = 0;
constexpr int PIN_MODE = 13;      // open = Fall Guard, wired to GND = Smart HVAC/Security
constexpr int PIN_ONBOARD_LED = 2;

// DSP / FSM parameters (report section 7). Initial values: tune on real hardware.
constexpr int N_SUB = dsp::N_SUB;  // LLTF subcarriers (first 128 bytes of CSI buffer)
// State thresholds live in include/fsm.h (host-tested in test/fsm_test.cpp).
constexpr uint32_t CAL_MS = 8000, CAL_SETTLE_MS = 5000, BOOT_SETTLE_MS = 15000, PING_INTERVAL_MS = 10;
static uint32_t calSettle = CAL_SETTLE_MS;  // longer at power-on: whoever plugged in the battery is still at the table

const char *STATE_NAME[] = {"EMPTY", "PRESENCE", "MOTION", "FALL_CANDIDATE", "FALL_ALERT"};

struct CsiFrame { int8_t buf[N_SUB * 2]; int8_t rssi, nf; uint8_t sig, mcs, cwb, stbc, fec, ant; };
static QueueHandle_t csiQueue;
static uint8_t apMac[6];
static volatile uint32_t csiCount = 0, rawCount = 0, lastLen = 0;
static uint8_t lastMac[6];

static float baseline = 0;        // empty-room score
static Fsm fsm;
static uint32_t calStart = 0, lastBeep = 0;
static uint32_t calN = 0;
static bool calibrating = false, calFailed = false;
static uint32_t calGen = 0;            // bumps on every successful calibration
static uint32_t lastFrameMs = 0;       // last time a fresh CSI score arrived
static bool phoneMovedSinceCal = false; // app saw the phone move: geometry changed, recalibrate
static uint32_t emptySince = 0;        // zone continuously EMPTY since (drift tracking)
static float lastRatio = 0;
static uint32_t pps = 0;
static float sens = 1.0f;                              // phone slider: scales all thresholds
static bool muted = false;
// Guided test: fixed timeline, phases logged to serial so captures are labelled without taps.
static uint32_t testStart = 0;
static uint32_t quietUntil = 0;   // touching the hotspot phone (= transmitter) is itself a spike
// Demo protocol: every situation the demo meets. Phone app shows the instruction for each phase.
static const char *PHASES[] = {"CALIBRATE - step back, gap clear", "EMPTY - stay away", "WAVE hand through the gap",
                               "HANDS AWAY", "SIT next to the gap, still", "WALK around the room, away from gap",
                               "WALK through the gap", "FALL - shake arm hard in the gap", "LIE STILL - arm flat in the gap", "DONE"};
static const uint32_t PHASE_END_S[] = {15, 30, 45, 60, 80, 100, 120, 123, 140, 0xFFFFFFFF};
constexpr int PHASE_DONE = 9;
static int testPhase() {
  if (!testStart) return -1;
  uint32_t t = (millis() - testStart) / 1000;
  int i = 0;
  while (t >= PHASE_END_S[i]) i++;
  return i;
}
static WebServer server(80);

// ---------- Core 0: CSI acquisition ----------
static void csiCallback(void *, wifi_csi_info_t *info) {
  rawCount++; if (info) { lastLen = info->len; memcpy(lastMac, info->mac, 6); }
  if (!info || !info->buf || info->len < (int)sizeof(CsiFrame::buf)) return;
  if (memcmp(info->mac, apMac, 6) != 0) return;   // only packets from our router
  CsiFrame f;
  memcpy(f.buf, info->buf, sizeof(f.buf));
  const wifi_pkt_rx_ctrl_t &rc = info->rx_ctrl;
  f.rssi = rc.rssi; f.nf = rc.noise_floor; f.sig = rc.sig_mode; f.mcs = rc.mcs;
  f.cwb = rc.cwb; f.stbc = rc.stbc; f.fec = rc.fec_coding; f.ant = rc.ant;
  xQueueSend(csiQueue, &f, 0);                     // drop when full, never block the Wi-Fi task
  csiCount++;
}

// ---------- Core 1: signal processing (include/csi_dsp.h, replay-tested) ----------
static dsp::Radar radar;                 // static: ~45 KB of calibration buffers
constexpr int N_VALID = dsp::N_VALID;
static int calRetries = 0;               // auto-retries left when someone moved during calibration
static const char *calStatus = "NONE";   // NONE / OK / BUSY / FAILED, shown on the phone

// ---------- Calibration ----------
static void startCalibration(bool retry = false) {
  if (!retry) calRetries = 2;
  if (!retry && millis() > 30000) calSettle = CAL_SETTLE_MS;
  calibrating = true;
  calStart = millis() - (retry ? calSettle : 0);       // a retry needs no second walk-away
  radar.calStart();
  Serial.println(retry ? "# CALIBRATING again: someone moved, measuring once more"
                       : calSettle > CAL_SETTLE_MS ? "# CALIBRATING: step away now; measuring empty room for 23 s"
                                                   : "# CALIBRATING: step away now; measuring empty room for 13 s");
}

static void finishCalibration() {
  calibrating = false;
  dsp::CalResult r = radar.calFinish();
  if (r == dsp::CAL_TOO_FEW) {
    calFailed = true;                                  // keep any previous codebook; phone shows the failure
    calStatus = "FAILED";
    Serial.printf("# Calibration failed: only %u CSI packets. Check Wi-Fi.\n", radar.calN);
    return;
  }
  if (r == dsp::CAL_BUSY && calRetries > 0) {
    calRetries--;
    Serial.printf("# Calibration busy (holdout p95 %.2f): retrying\n", radar.calP95);
    startCalibration(true);
    return;
  }
  baseline = radar.baseline;
  const dsp::RoomThresholds &t = radar.room;
  fsm.setThresholds(t.presence, t.motion, t.fall, t.jMoving, t.jStill, t.jPresence);
  lastRatio = 0;
  fsm.reset();
  calFailed = false;
  phoneMovedSinceCal = false;
  calStatus = r == dsp::CAL_BUSY ? "BUSY" : "OK";
  calGen++;
  Serial.printf("# Baseline learned (%s): %.5f, %u packets, room p95 %.2f jitter %.2f -> P%.2f M%.2f F%.2f jM%.2f jS%.2f\n",
                calStatus, baseline, radar.calN, radar.calP95, radar.calJitter, t.presence, t.motion, t.fall, t.jMoving, t.jStill);
}

static void feedCalibration(const float *x) {
  if (millis() - calStart < calSettle) return;      // let whoever pressed the button walk away
  radar.calAdd(x);
  if (millis() - calStart >= calSettle + CAL_MS) finishCalibration();
}

// ---------- FSM ----------
static bool hvacFromPhone = false;                     // toggled from the dashboard
static bool hvacMode() { return (digitalRead(PIN_MODE) == LOW) != hvacFromPhone; }  // phone toggle flips the pin setting

// ---------- Outputs ----------
static hd44780_I2Cexp lcd;
static bool lcdReady = false;

static void lcdLine(int row, const char *text) {
  static char previous[2][17] = {};
  char line[17];
  snprintf(line, sizeof(line), "%-16.16s", text);
  if (!lcdReady || !strcmp(previous[row], line)) return;
  if (lcd.setCursor(0, row) || lcd.print(line) != 16) {
    lcdReady = false;
    Serial.println("# LCD write failed, continuing with phone only");
    return;
  }
  memcpy(previous[row], line, sizeof(line));
}

static void driveOutputs(uint32_t now) {
  const State state = fsm.state;
  const bool stale = (int32_t)(now - lastFrameMs) > 1000;
  const bool live = !calibrating && !calFailed && baseline > 0 && !stale;
  bool blink = (now / 250) % 2;
  bool red = state == MOTION || (state == FALL_CANDIDATE && blink);
  digitalWrite(PIN_LED_GREEN, live && state == EMPTY);
  digitalWrite(PIN_LED_YELLOW, live && (state == PRESENCE || state == MOTION || state == FALL_CANDIDATE));
  digitalWrite(PIN_LED_RED, state == FALL_ALERT || (live && red));
  digitalWrite(PIN_ONBOARD_LED, calibrating ? blink : state != EMPTY);
  // Relay: room load on while occupied, off after empty-room timeout.
  const bool occupied = lampOn(now, fsm.lastPresenceMs, live);
  if (!occupied) fsm.lastPresenceMs = 0;  // Don't resume an old hold after signal loss or millis() wrap.
  digitalWrite(PIN_RELAY, occupied);

  static uint32_t lastDisplay = 0;
  if (lcdReady && now - lastDisplay >= 500) {
    lastDisplay = now;
    char line[17];
    const char *mode = hvacMode() ? "SECURITY" : "FALL GUARD";
    if (live) snprintf(line, sizeof(line), "%-10s%5.2fx", mode, min(lastRatio, 99.99f));
    else snprintf(line, sizeof(line), "%s", mode);
    lcdLine(0, line);
    lcdLine(1, panelStatus(fsm, calibrating, calFailed, stale || baseline <= 0));
  }

  // Buzzer: beep pattern on fall alert, short chirp on intrusion (security mode).
  static bool buzzing = false;
  const bool intrusion = live && hvacMode() && state == MOTION;
  if (intrusion && now - lastBeep > 2000) {
    lastBeep = now;
    Serial.println("# INTRUSION: significant motion");
  }
  const bool want = !muted && ((state == FALL_ALERT && blink) || (intrusion && now - lastBeep < 150));
  if (want != buzzing) {
    if (want) tone(PIN_BUZZER, state == FALL_ALERT ? 2000 : 1200); else noTone(PIN_BUZZER);
    buzzing = want;
  }
}

static bool buttonPressed() {
  static bool prev = false;
  static uint32_t lastChange = 0;
  bool down = digitalRead(PIN_CAL_BTN) == LOW || digitalRead(PIN_BOOT_BTN) == LOW;
  if (down != prev && millis() - lastChange > 50) {
    prev = down;
    lastChange = millis();
    return down;
  }
  return false;
}

// ---------- Phone dashboard ----------
static void clearAlert() {
  fsm.clearAlert();
  Serial.println("# Alert cleared");
}

static void startWeb() {
  server.on("/run", [] { if (fsm.state == FALL_ALERT) { server.send(409, "text/plain", "clear the alert first"); return; } quietUntil = millis() + 5000; testStart = millis(); startCalibration(); calRetries = 0; server.send(200, "text/plain", "ok"); });
  server.on("/", [] { Serial.println("# web: /"); server.send_P(200, "text/html", DASHBOARD_HTML); });
  server.on("/state", [] {
    // (no quiet window here: /state is polled constantly and does not involve touching the phone)
    char j[1024];
    int n = snprintf(j, sizeof(j),
             "{\"state\":\"%s\",\"ratio\":%.2f,\"pps\":%u,\"rssi\":%d,\"calibrating\":%s,\"mode\":\"%s\","
             "\"moved\":%s,\"stale\":%s,\"calGen\":%u,\"calFail\":%s,\"calStatus\":\"%s\",\"roomP95\":%.2f,\"jitter\":%.3f,\"th\":[%.2f,%.2f,%.2f],\"sens\":%.2f,\"muted\":%s,\"test\":%s,\"baseline\":%.4f,\"up\":%lu,\"ch\":%d,\"phase\":%d,\"amp\":[",
             STATE_NAME[fsm.state], lastRatio, pps, WiFi.RSSI(), calibrating ? "true" : "false",
             hvacMode() ? "SECURITY" : "FALL_GUARD",
             phoneMovedSinceCal ? "true" : "false", millis() - lastFrameMs > 1000 ? "true" : "false", calGen, calFailed ? "true" : "false", calStatus, radar.calP95, fsm.jitter, fsm.tPresence * sens, fsm.tMotion * sens,
             fsm.tFall * sens, sens, muted ? "true" : "false", fsm.test ? "true" : "false", baseline, millis() / 1000, WiFi.channel(), testPhase());
    for (int i = 0; i < N_VALID; i++)                  // per-subcarrier disturbance vs empty room, for the heatmap
      n += snprintf(j + n, sizeof(j) - n, i ? ",%d" : "%d", (int)constrain(radar.resid[i] * 255, 0, 255));
    snprintf(j + n, sizeof(j) - n, "]}");
    server.send(200, "application/json", j);
  });
  server.on("/cal", [] { if (fsm.state == FALL_ALERT) { server.send(409, "text/plain", "clear the alert first"); return; } quietUntil = millis() + 5000; Serial.println("# web: /cal"); startCalibration(); server.send(200, "text/plain", "ok"); });
  server.on("/clear", [] { quietUntil = millis() + 5000; clearAlert(); server.send(200, "text/plain", "ok"); });
  server.on("/sens", [] { quietUntil = millis() + 5000;
    sens = constrain(server.arg("v").toFloat(), 0.3f, 5.0f);
    server.send(200, "text/plain", "ok");
  });
  server.on("/moved", [] {                           // app: phone accelerometer saw the phone being moved
    quietUntil = millis() + 5000;
    fsm.phoneMoved();
    if (!calibrating) phoneMovedSinceCal = true;
    Serial.println("# phone moved");
    server.send(200, "text/plain", "ok");
  });
  server.on("/mute", [] { quietUntil = millis() + 5000; muted = !muted; server.send(200, "text/plain", "ok"); });
  server.on("/test", [] { if (fsm.state == FALL_ALERT) { server.send(409, "text/plain", "clear the alert first"); return; } quietUntil = millis() + 5000;                              // alarm-path self test, shown as TEST on the phone
    fsm.testAlarm();
    server.send(200, "text/plain", "ok");
  });
  server.on("/mode", [] { if (fsm.state == FALL_ALERT) { server.send(409, "text/plain", "clear the alert first"); return; } quietUntil = millis() + 5000; hvacFromPhone = !hvacFromPhone; fsm.clearAlert(); server.send(200, "text/plain", "ok"); });
  server.enableCORS(true);                             // the phone app loads from http://localhost
  server.begin();
  Serial.printf("# DASHBOARD: open http://%s/ on your phone\n", WiFi.localIP().toString().c_str());
}

// ---------- Setup ----------
static volatile uint32_t pingOk = 0, pingFail = 0;
static void startPingTraffic() {
  esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
  cfg.target_addr.type = IPADDR_TYPE_V4;
  cfg.target_addr.u_addr.ip4.addr = static_cast<uint32_t>(WiFi.gatewayIP());
  cfg.count = ESP_PING_COUNT_INFINITE;
  cfg.interval_ms = PING_INTERVAL_MS;                  // ~100 replies/s from the router
  cfg.data_size = 1;
  cfg.task_stack_size = 4096;
  esp_ping_callbacks_t cbs = {};
  cbs.on_ping_success = [](esp_ping_handle_t, void *) { pingOk++; };
  cbs.on_ping_timeout = [](esp_ping_handle_t, void *) { pingFail++; };
  esp_ping_handle_t h;
  ESP_ERROR_CHECK(esp_ping_new_session(&cfg, &cbs, &h));
  ESP_ERROR_CHECK(esp_ping_start(h));
}

static void startCsi() {
  wifi_csi_config_t c = {};
  c.lltf_en = true;
  c.htltf_en = true;
  c.stbc_htltf2_en = false;
  c.ltf_merge_en = true;
  c.channel_filter_en = false;
  c.manu_scale = false;
  ESP_ERROR_CHECK(esp_wifi_set_csi_config(&c));
  ESP_ERROR_CHECK(esp_wifi_set_csi_rx_cb(csiCallback, nullptr));
  ESP_ERROR_CHECK(esp_wifi_set_csi(true));
}

void setup() {
  Serial.begin(921600);
  for (int p : {PIN_LED_GREEN, PIN_LED_YELLOW, PIN_LED_RED, PIN_BUZZER, PIN_RELAY, PIN_ONBOARD_LED}) {
    pinMode(p, OUTPUT);
    digitalWrite(p, LOW);
  }
  pinMode(PIN_CAL_BTN, INPUT_PULLUP);
  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  pinMode(PIN_MODE, INPUT_PULLUP);

  Wire.setPins(21, 22);  // hd44780_I2Cexp calls Wire.begin() during detection.
  int lcdStatus = lcd.begin(16, 2);
  lcdReady = lcdStatus == 0;
  Serial.printf("# LCD init: %d (0 = ready)\n", lcdStatus);
  lcdLine(0, "Hush Hush");
  lcdLine(1, "Joining WiFi");

  csiQueue = xQueueCreate(64, sizeof(CsiFrame));

  Serial.printf("\n# ESP32 CSI Radar. Connecting to %s", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("csi-radar");                       // easy to spot in the hotspot device list
  WiFi.setSleep(false);                                // power save would starve CSI
  startCsi();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (int tries = 1; WiFi.status() != WL_CONNECTED; tries++) {
    delay(300);
    Serial.print('.');
    digitalWrite(PIN_ONBOARD_LED, !digitalRead(PIN_ONBOARD_LED));
    if (tries % 50 == 0) {                             // ~15 s: show why, and what is visible
      Serial.printf("\n# Still not connected (status %d). Visible 2.4 GHz networks:\n", WiFi.status());
      WiFi.disconnect();
      delay(100);
      int n = WiFi.scanNetworks();
      Serial.printf("#   scan result: %d\n", n);
      for (int i = 0; i < n; i++) Serial.printf("#   '%s' ch%d %ddBm\n", WiFi.SSID(i).c_str(), WiFi.channel(i), WiFi.RSSI(i));
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
  }
  memcpy(apMac, WiFi.BSSID(), 6);
  Serial.printf("\n# Connected. IP %s, gateway %s, channel %d, RSSI %d\n", WiFi.localIP().toString().c_str(),
                WiFi.gatewayIP().toString().c_str(), WiFi.channel(), WiFi.RSSI());

  startPingTraffic();
  startWeb();
  Serial.printf("# Mode: %s. Baseline: %.5f\n", hvacMode() ? "SMART HVAC/SECURITY" : "FALL GUARD", baseline);
  calSettle = BOOT_SETTLE_MS;                         // new room/AP each boot: always re-baseline
  startCalibration();
}

// ---------- Loop (core 1) ----------
void loop() {
  uint32_t now = millis();
  CsiFrame f;
  while (xQueueReceive(csiQueue, &f, pdMS_TO_TICKS(5)) == pdTRUE) {
    // Raw dump for offline analysis: rx_ctrl fields + 128 raw CSI bytes (imag,real pairs) as hex.
    char line[300];
    int n = snprintf(line, sizeof(line), "R,%u,%d,%d,%u,%u,%u,%u,%u,%u,", millis(), f.rssi, f.nf, f.sig, f.mcs, f.cwb, f.stbc, f.fec, f.ant);
    for (int i = 0; i < N_SUB * 2; i++) n += snprintf(line + n, sizeof(line) - n, "%02x", (uint8_t)f.buf[i]);
    Serial.println(line);
    float x[N_VALID];
    if (calibrating) { if (dsp::normalize(f.buf, x)) feedCalibration(x); continue; }
    float ratio = radar.process(f.buf, x);
    if (ratio < 0) continue;
    lastRatio = ratio;
    lastFrameMs = millis();
    // drift tracking: only while the zone has been confidently empty and still for 10 s
    if (fsm.state == EMPTY && fsm.jitter < fsm.jStill && emptySince && millis() - emptySince > 10000) radar.adapt(x);
  }

  server.handleClient();
  static int lastPhase = -1;
  int ph = testPhase();
  if (ph != lastPhase) {
    if (ph >= 0) Serial.printf("# phase %d %s\n", ph, PHASES[ph]);
    lastPhase = ph;
  }
  if (buttonPressed()) {
    quietUntil = millis() + 5000;
    if (fsm.state == FALL_ALERT) clearAlert();
    else startCalibration();
  }
  driveOutputs(now);

  static uint32_t lastPrint = 0, lastCount = 0;
  static bool alertLogged = false;
  if (now - lastPrint >= 100) {                        // Serial Plotter format, 10 Hz
    uint32_t c = csiCount;
    if (now / 1000 != lastPrint / 1000) {
      pps = c - lastCount;
      lastCount = c;
      // hotspot restarted / reconnected: follow its (possibly new) BSSID so the CSI filter keeps matching
      if (WiFi.status() == WL_CONNECTED && memcmp(apMac, WiFi.BSSID(), 6) != 0) memcpy(apMac, WiFi.BSSID(), 6);
    }
    // FSM runs at a fixed 10 Hz so its timing does not depend on packets/s
    // signed: a web handler may have set calStart after `now` was taken (unsigned would underflow)
    if (calibrating && (int32_t)(now - calStart) >= (int32_t)(calSettle + CAL_MS + 2000)) finishCalibration();  // no frames arrived
    // a frozen ratio (no CSI) would look perfectly "still" and could fake a fall: hold the FSM instead
    const bool stale = (int32_t)(now - lastFrameMs) > 1000;  // signed: lastFrameMs can be newer than now
    if (!calibrating && baseline > 0) {
      if (stale) fsm.noData();
      else fsm.tick(lastRatio, now, sens, !hvacMode(), (int32_t)(now - quietUntil) < 0);
      emptySince = fsm.state == EMPTY && !stale ? (emptySince ? emptySince : now) : 0;
    }
    if (fsm.state == FALL_ALERT && !alertLogged) Serial.println(fsm.test ? "# TEST ALARM" : "# FALL ALERT! Press BOOT / GPIO14 to clear");
    alertLogged = fsm.state == FALL_ALERT;
    Serial.printf("ratio:%.2f,jitter:%.3f,presence:%.1f,motion:%.1f,fall:%.1f,state:%d,pps:%u,sens:%.2f\n", lastRatio, fsm.jitter,
                  fsm.tPresence * sens, fsm.tMotion * sens, fsm.tFall * sens, (int)fsm.state, pps, sens);
    lastPrint = now;
    if (now % 3000 < 100) Serial.printf("# dbg raw=%u ok=%u len=%u mac=%02x:%02x:%02x:%02x:%02x:%02x ap=%02x:%02x:%02x:%02x:%02x:%02x rssi=%d ping=%u/%u\n", rawCount, csiCount, lastLen, lastMac[0],lastMac[1],lastMac[2],lastMac[3],lastMac[4],lastMac[5], apMac[0],apMac[1],apMac[2],apMac[3],apMac[4],apMac[5], WiFi.RSSI(), pingOk, pingFail);
  }
}
