// CSI Radar client. Same file runs inside the Android app (page origin http://localhost,
// ESP32 address typed once) and when the ESP32 serves it directly (same origin).
const $ = (id) => document.getElementById(id);
const IN_APP = location.hostname === "localhost";
const store = { get: (k) => { try { return localStorage.getItem(k); } catch { return null; } },
  set: (k, v) => { try { localStorage.setItem(k, v); } catch {} } };
let BASE = "";

const SAY = {
  EMPTY: ["The room is still.", "--ink-3"],
  PRESENCE: ["Someone is here.", "--human"],
  MOTION: ["Someone is moving.", "--machine"],
  FALL_CANDIDATE: ["Did they fall?", "--check"],
  FALL_ALERT: ["They fell.", "--check"],
  CAL: ["Learning the empty room.", "--ink-3"],
  STALE: ["No signal.", "--check"],
};
const EVENT = { EMPTY: "The zone went quiet.", PRESENCE: "Someone entered the zone.", MOTION: "Large movement.",
  FALL_CANDIDATE: "A sudden spike. Watching for stillness.", FALL_ALERT: "Fall alert raised.", CAL: "Calibration started.", STALE: "The CSI stream stopped." };
const FIG = {
  stand: '<circle class="head" cx="50" cy="16" r="10"/><path d="M50 28v44M50 40l-18 22M50 40l18 22M50 72l-14 40M50 72l14 40"/>',
  move: '<circle class="head" cx="54" cy="16" r="10"/><path d="M52 28l-4 44M51 40l-22 12M51 40l16 24M48 72l-22 36M48 72l18 38"/>',
  fall: '<circle class="head" cx="16" cy="98" r="10"/><path d="M28 102h44M40 102l10-16M58 102l8-16M72 102l14-8M72 102l14 10"/>',
  none: '<circle cx="50" cy="16" r="10" stroke-dasharray="3 5"/><path d="M50 28v44M50 40l-18 22M50 40l18 22M50 72l-14 40M50 72l14 40" stroke-dasharray="3 7" opacity=".45"/>',
};
// must match PHASES in src/main.cpp (same order); the last entry is DONE
const PHASES = ["Calibrating. Step back, keep the gap clear.", "Stay away. The zone should read empty.", "Wave your hand through the gap.",
  "Hands away.", "Sit next to the gap. Stay still.", "Walk around the room, away from the gap.", "Walk through the gap.",
  "Fall: shake your arm hard in the gap.", "Lie still: arm flat on the table in the gap. Freeze.", "Done."];
const PHASE_DONE = PHASES.length - 1;

const css = (v) => getComputedStyle(document.documentElement).getPropertyValue(v).trim();
let ac, last = "", lastOk = 0, busy = false, sensInit = false, lastAlarm = 0, lastPhase = -1, calGen = -1;
let hist = [], cols = [], events = [], steadySince = 0, evTotal = 0, evSeen = 0;

// --- screens: Live (default, what the room shows), Signal (the proof), Log (what happened), Setup ---
const desktop = matchMedia("(min-width: 1000px)");
let tab = store.get("tab") || "live";
function setTab(t) {
  tab = t;
  store.set("tab", t);
  $("monitor").dataset.tab = t;
  document.querySelectorAll("#tabs [role=tab]").forEach((b) => {
    b.setAttribute("aria-selected", String(b.dataset.tab === t));
    b.tabIndex = b.dataset.tab === t ? 0 : -1;
  });
  window.scrollTo(0, 0);
  badges();
}
function badges() {
  if (desktop.matches || tab === "log") evSeen = evTotal;  // the log is on screen
  const unread = evTotal - evSeen;
  $("b-log").hidden = !unread;
  $("b-log").textContent = unread > 9 ? "9+" : unread;
}
document.querySelectorAll("#tabs [role=tab]").forEach((b) => {
  b.addEventListener("click", () => setTab(b.dataset.tab));
  b.addEventListener("keydown", (e) => {                     // tablist keyboard pattern
    const order = ["live", "signal", "log", "setup"], i = order.indexOf(b.dataset.tab);
    const j = e.key === "ArrowRight" ? (i + 1) % 4 : e.key === "ArrowLeft" ? (i + 3) % 4 : -1;
    if (j >= 0) { setTab(order[j]); $("t-" + order[j]).focus(); }
  });
});
desktop.addEventListener("change", badges);

// canvases render at device resolution for whatever size the layout gives them; hidden ones skip drawing
function fit(c) {
  const w = c.clientWidth, h = c.clientHeight, d = window.devicePixelRatio || 1;
  if (!w || !h) return 0;
  if (c.width !== Math.round(w * d) || c.height !== Math.round(h * d)) { c.width = Math.round(w * d); c.height = Math.round(h * d); }
  return d;
}

function audio() { try { ac = ac || new (window.AudioContext || window.webkitAudioContext)(); ac.resume(); } catch {} }
function tone(f, d) {
  if (!ac) return;
  const o = ac.createOscillator(), g = ac.createGain();
  o.type = "square"; o.frequency.value = f; g.gain.value = 0.2;
  o.connect(g); g.connect(ac.destination); o.start(); o.stop(ac.currentTime + d);
}
const buzz = (p) => { try { navigator.vibrate && navigator.vibrate(p); } catch {} };
async function wake() { try { await navigator.wakeLock.request("screen"); } catch {} }
document.addEventListener("visibilitychange", () => { if (!document.hidden) wake(); });

function cmd(c) {
  audio();
  return fetch(BASE + "/" + c).then((r) => { if (r.status === 409) addEvent("Clear the alert first.", css("--check")); return poll(); }).catch(() => {});
}
document.querySelectorAll("[data-cmd]").forEach((b) => b.addEventListener("click", () => cmd(b.dataset.cmd)));
$("testBtn").onclick = () => { if (confirm("Trigger a test alarm? It is labelled as a test.")) cmd("test"); };
$("sens").oninput = (e) => { $("sensVal").textContent = (+e.target.value).toFixed(1) + "×"; };
$("sens").onchange = (e) => fetch(BASE + "/sens?v=" + (1 / e.target.value).toFixed(2)).catch(() => {});
$("addrBtn").onclick = () => {
  clearInterval(start.timer); start.timer = 0;
  last = ""; sensInit = false; lastPhase = -1; calGen = -1; hist = []; cols = []; events = []; lastOk = 0;
  $("timeline").innerHTML = ""; $("evCount").textContent = "0"; $("alarm").hidden = true; $("guide").hidden = true;
  $("monitor").hidden = true; $("connect").hidden = false; $("addrBtn").hidden = true; $("tabs").hidden = true;
  evTotal = evSeen = 0; badges();
};

function addEvent(text, color) {
  events.unshift([new Date().toLocaleTimeString([], { hour: "2-digit", minute: "2-digit", second: "2-digit" }), text, color]);
  events.length = Math.min(events.length, 40);
  evTotal++;
  badges();
  $("timeline").innerHTML = events.map((e) =>
    `<li><span class="mark" style="background:${e[2]}"></span><div><div class="t">${e[1]}</div><div class="machine">${e[0]}</div></div></li>`).join("");
  $("evCount").textContent = events.length;
}

function waterfall(a) {
  cols.push(a); if (cols.length > 600) cols.shift();
  $("nsub").textContent = a.length + " subcarriers";
  const c = $("wf"), d = fit(c);
  if (!d) return;
  const x = c.getContext("2d"), W = c.width, H = c.height, cw = 3 * d, n = a.length, bh = H / n;
  const shown = cols.slice(-Math.ceil(W / cw));
  x.fillStyle = css("--bg"); x.fillRect(0, 0, W, H);
  x.fillStyle = css("--machine");
  shown.forEach((cl, t) => cl.forEach((z, i) => {
    x.globalAlpha = Math.min(1, 0.04 + z / 110);
    x.fillRect(W - (shown.length - t) * cw, i * bh, cw, bh + 0.6);   // newest column at the right edge
  }));
  x.globalAlpha = 1;
}

function graph(th) {
  const c = $("graph"), d = fit(c);
  if (!d) return;
  const x = c.getContext("2d"), W = c.width, H = c.height;
  const m = Math.max(th[2] * 1.25, ...hist) * 1.05, y = (v) => H - (v / m) * H;
  x.clearRect(0, 0, W, H);
  [[th[0], "--human"], [th[1], "--machine"], [th[2], "--check"]].forEach(([v, col]) => {
    x.strokeStyle = css(col); x.setLineDash([3 * d, 4 * d]); x.lineWidth = d;
    x.beginPath(); x.moveTo(0, y(v)); x.lineTo(W, y(v)); x.stroke();
  });
  x.setLineDash([]); x.strokeStyle = css("--ink"); x.lineWidth = 1.5 * d; x.beginPath();
  hist.forEach((v, i) => { const px = (i * W) / Math.max(1, hist.length - 1); i ? x.lineTo(px, y(v)) : x.moveTo(px, y(v)); });
  x.stroke();
  x.strokeStyle = css("--rule"); x.beginPath(); x.moveTo(0, H - 0.5); x.lineTo(W, H - 0.5); x.stroke();
}

function health(s) {
  // drift: something is "there" but nothing moves for a minute (moved chair, or the room changed)
  const steady = (s.state === "PRESENCE" || s.state === "MOTION") && s.jitter < 0.22 && !s.calibrating && !s.stale;
  steadySince = steady ? steadySince || Date.now() : 0;
  const C = { ok: css("--ink-3"), warn: css("--human"), bad: css("--check") };
  const rows = [
    s.pps >= 40 ? ["ok", "The stream is healthy.", `${s.pps} packets/s`]
      : s.pps >= 15 ? ["warn", "The stream is thin; reactions lag.", `${s.pps} packets/s · move phone closer`]
      : ["bad", "Barely any signal is arriving.", `${s.pps} packets/s · hotspot must be 2.4 GHz, screen on`],
    s.rssi > -65 ? ["ok", "The link is strong.", `${s.rssi} dBm`]
      : s.rssi > -78 ? ["warn", "The link is weak.", `${s.rssi} dBm`] : ["bad", "The link is very weak.", `${s.rssi} dBm · move closer`],
    s.moved ? ["warn", "The phone moved.", "the room looks different now · calibrate again"]
      : s.calFail ? ["bad", "Calibration failed.", "too few packets · check hotspot, then calibrate again"]
      : s.calStatus === "BUSY" ? ["warn", "Someone moved while calibrating.", `room noise ${s.roomP95.toFixed(2)} · clear the gap, calibrate again`]
      : s.baseline > 0 ? ["ok", "The empty room is learned.", `room noise ${(s.roomP95 || 0).toFixed(2)} · thresholds ${s.th[0].toFixed(1)} / ${s.th[1].toFixed(1)} / ${s.th[2].toFixed(1)}`]
      : ["bad", "Not calibrated yet.", "empty the zone · tap calibrate"],
    steadySince && Date.now() - steadySince > 60000 ? ["warn", "A steady change for a minute.", "if nobody is in the gap: the room changed · calibrate again"]
      : s.state === "EMPTY" && s.ratio > s.th[0] * 0.8 ? ["warn", "The background is restless.", "recalibrate or lower sensitivity"]
      : ["ok", "The background is calm.", `ratio ${s.ratio.toFixed(2)}×`],
    s.muted ? ["warn", "The ESP32 speaker is muted.", "phone alarm still on"] : ["ok", "The ESP32 speaker is armed.", "gpio 25"],
  ];
  $("b-setup").hidden = rows.every((r) => r[0] === "ok");     // Setup tab dot: something needs attention
  $("health").innerHTML = rows.map((r) =>
    `<li><span class="mark" style="background:${C[r[0]]}"></span><div><div class="t">${r[1]}</div><div class="machine">${r[2]}</div></div></li>`).join("");
}

function render(s) {
  const k = s.calibrating ? "CAL" : s.stale && s.baseline > 0 && s.state !== "FALL_ALERT" ? "STALE" : s.state, col = css(SAY[k][1]);
  document.documentElement.style.setProperty("--st", `var(${SAY[k][1]})`);
  if (!sensInit) { sensInit = true; const v = (1 / s.sens).toFixed(1); $("sens").value = v; $("sensVal").textContent = v + "×"; }

  $("say").textContent = SAY[k][0];
  $("b-live").classList.toggle("on", tab !== "live" && !desktop.matches && k !== "EMPTY");  // state seen from other screens
  $("readout").textContent = `${k === "CAL" ? "calibrating" : k === "STALE" ? "no csi" : s.state.replace("_", " ")} · ratio ${s.ratio.toFixed(2)}× · jitter ${s.jitter.toFixed(2)} · pps ${String(s.pps).padStart(3, "0")} · rssi ${s.rssi}`;
  const pose = k === "FALL_ALERT" || k === "FALL_CANDIDATE" ? "fall" : k === "MOTION" ? "move" : k === "PRESENCE" ? "stand" : "none";
  if ($("fig").dataset.p !== pose) { $("fig").innerHTML = FIG[pose]; $("fig").dataset.p = pose; }

  const m = s.th[2] * 1.25;
  $("fill").style.width = Math.min(100, (s.ratio / m) * 100) + "%";
  ["tP", "tM", "tF"].forEach((id, i) => ($(id).style.left = (s.th[i] / m) * 100 + "%"));
  $("rnow").textContent = s.ratio.toFixed(2) + "×";
  $("fz").setAttribute("ry", 18 + Math.min(16, s.ratio * 3));
  $("you").setAttribute("r", k === "EMPTY" || k === "CAL" ? 0 : 5 + Math.min(8, s.ratio));

  hist.push(s.ratio); if (hist.length > 150) hist.shift();
  graph(s.th); waterfall(s.amp); health(s);

  $("modeBtn").textContent = s.mode === "SECURITY" ? "Mode · security" : "Mode · fall guard";
  $("muteBtn").textContent = s.muted ? "Unmute speaker" : "Mute speaker";

  if (k !== last) {
    if (last) addEvent(k === "FALL_ALERT" && s.test ? "Test alarm triggered." : EVENT[k], col);
  }
  if (calGen >= 0 && s.calGen !== calGen)
    addEvent(s.calStatus === "BUSY" ? "Calibrated, but someone moved. Calibrate again." : "The empty room is learned.", css(s.calStatus === "BUSY" ? "--human" : "--ink-3"));
  if (last === "CAL" && k !== "CAL" && s.calFail) addEvent("Calibration failed: too few packets.", css("--check"));
  calGen = s.calGen;
  if (k !== last) {
    if (k === "MOTION" && s.mode === "SECURITY") { tone(1200, 0.15); buzz(150); }
  }

  const alarm = k === "FALL_ALERT";
  $("alarm").hidden = !alarm;
  if (alarm) {
    $("alarmTitle").textContent = s.test ? "TEST ALARM." : "FALL DETECTED.";
    $("alarmSub").textContent = s.test ? "This is a self-test of the alarm path, not a detection." : "They moved suddenly, then stopped. Go to them.";
    $("alarmMachine").textContent = `ratio ${s.ratio.toFixed(2)}× · uptime ${Math.floor(s.up / 60)} min`;
    if (Date.now() - lastAlarm > 900) { lastAlarm = Date.now(); tone(1800, 0.25); setTimeout(() => tone(1300, 0.25), 320); buzz([300, 120, 300]); }
  }

  const ph = s.phase;
  $("guide").hidden = !(ph >= 0 && ph < PHASE_DONE);
  if (ph !== lastPhase && ph >= 0 && ph < PHASE_DONE) { $("guideText").textContent = PHASES[ph]; tone(1000, 0.12); }
  lastPhase = ph;
  last = k;
}

function poll() {
  if (busy) return Promise.resolve();
  busy = true;
  const ctl = new AbortController(); const t = setTimeout(() => ctl.abort(), 1500);
  return fetch(BASE + "/state", { signal: ctl.signal }).then((r) => r.json()).then((s) => { lastOk = Date.now(); render(s); })
    .catch(() => {}).finally(() => { clearTimeout(t); busy = false; });
}

setInterval(() => {
  const on = Date.now() - lastOk < 2000;
  $("pill").classList.toggle("live", on); $("pillText").textContent = on ? "live" : "offline";
}, 500);

// The phone is the transmitter: if it moves, the whole channel changes and could look like a fall.
// Only the app on the hotspot phone reports this (a second viewer's own movement means nothing).
let gRef = null, lastMovedSent = 0;
function onMotion(e) {
  const g = e.accelerationIncludingGravity;
  if (!g || g.x == null) return;
  const v = [g.x, g.y, g.z], n = Math.hypot(...v) || 1, u = v.map((c) => c / n);
  if (!gRef) { gRef = u; return; }
  const tilt = Math.acos(Math.min(1, u[0] * gRef[0] + u[1] * gRef[1] + u[2] * gRef[2])) * 180 / Math.PI;
  const shake = Math.abs(n - 9.81);
  gRef = gRef.map((c, i) => c * 0.98 + u[i] * 0.02);           // follows slow settling only
  if ((tilt > 8 || shake > 2.5) && Date.now() - lastMovedSent > 2000) {
    lastMovedSent = Date.now();
    gRef = u;
    fetch(BASE + "/moved").catch(() => {});
    addEvent("The phone moved. Calibrate again.", css("--human"));
  }
}

function start() {
  $("connect").hidden = true; $("monitor").hidden = false; $("addrBtn").hidden = !IN_APP; $("tabs").hidden = false;
  setTab(tab);
  if (IN_APP && !start.motion) { start.motion = true; window.addEventListener("devicemotion", onMotion); }
  audio(); wake(); poll();
  if (!start.timer) start.timer = setInterval(poll, 200);
}

$("go").onclick = () => {
  if (IN_APP) {
    const a = $("addr").value.trim().replace(/^https?:\/\//, "").replace(/\/$/, "");
    if (!/^[\w.-]+(:\d+)?$/.test(a)) { $("connErr").textContent = "type the ESP32 address, e.g. 192.168.216.242"; return; }
    store.set("addr", a); BASE = "http://" + a;
    $("connErr").textContent = "reaching " + a + " …";
    audio();
    const ctl = new AbortController(); setTimeout(() => ctl.abort(), 2500);
    fetch(BASE + "/state", { signal: ctl.signal }).then((r) => r.json()).then(() => { $("connErr").textContent = ""; start(); })
      .catch(() => { $("connErr").textContent = "no answer from " + a + " · same hotspot? esp32 on? allow nearby devices in app settings"; });
  } else start();
};
$("addr").value = store.get("addr") || "192.168.216.242";
if (!IN_APP) $("addr").closest(".field").hidden = true;
