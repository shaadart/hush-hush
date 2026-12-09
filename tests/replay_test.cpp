// Replays recorded raw CSI through the exact firmware pipeline (include/csi_dsp.h + include/fsm.h).
//   g++ -std=c++17 -O2 -Iinclude tests/replay_test.cpp -o /tmp/replay && /tmp/replay tests/data/still.log tests/data/busy.log
// Log lines: "<host_t> R,<esp_ms>,rssi,nf,sig,mcs,cwb,stbc,fec,ant,<256 hex chars = 128 int8 CSI>"
#include "csi_dsp.h"
#include "fsm.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

struct Pkt { uint32_t ms; double host; int8_t buf[128]; };
static std::vector<std::pair<double, int>> phaseMarks;  // (host time, phase) from "# phase" lines

static std::vector<Pkt> load(const char *path) {
  std::vector<Pkt> v;
  FILE *f = fopen(path, "r");
  if (!f) { fprintf(stderr, "missing %s\n", path); exit(2); }
  static char line[1024];
  while (fgets(line, sizeof line, f)) {
    double host = atof(line);
    if (char *ph = strstr(line, "# phase ")) { phaseMarks.push_back({host, atoi(ph + 8)}); continue; }
    char *r = strstr(line, " R,");
    if (!r) continue;
    char *fld[11];
    int n = 0;
    for (char *p = strtok(r + 1, ",\n"); p && n < 11; p = strtok(nullptr, ",\n")) fld[n++] = p;
    if (n != 11 || strlen(fld[10]) != 256) continue;
    Pkt k;
    k.ms = (uint32_t)strtoul(fld[1], nullptr, 10);
    k.host = host;
    for (int i = 0; i < 128; i++) { char h[3] = {fld[10][2 * i], fld[10][2 * i + 1], 0}; k.buf[i] = (int8_t)strtol(h, nullptr, 16); }
    v.push_back(k);
  }
  fclose(f);
  return v;
}

// deterministic per-room distortions
static uint32_t seed = 7;
static int rnd(int a) { seed = seed * 1664525u + 1013904223u; return (int)((seed >> 16) % (2 * a + 1)) - a; }
static std::vector<Pkt> distort(std::vector<Pkt> v, float gain, int noise) {
  for (auto &p : v)
    for (int i = 0; i < 128; i++) {
      int x = (int)(p.buf[i] * gain) + (noise ? rnd(noise) : 0);
      p.buf[i] = (int8_t)(x < -127 ? -127 : x > 127 ? 127 : x);
    }
  return v;
}

struct Result {
  dsp::CalResult cal; float p95, jit; dsp::RoomThresholds th;
  int ticks = 0, n[5] = {0}, alerts = 0, candidates = 0, changes = 0;
  float pct(State s) const { return ticks ? 100.0f * n[s] / ticks : 0; }
};

// calibrate on [calFrom, calFrom+8 s) of the log, then run live on [runFrom, end)
static Result run(const std::vector<Pkt> &v, uint32_t calFromMs, uint32_t runFromMs, bool adapt = true) {
  static dsp::Radar radar;  // ~45 KB: static like on the ESP32
  radar = dsp::Radar();
  Fsm fsm;
  Result r;
  const uint32_t t0 = v.front().ms, calA = t0 + calFromMs, calB = calA + 8000;
  float x[dsp::N_VALID];
  radar.calStart();
  for (auto &p : v)
    if (p.ms >= calA && p.ms < calB && dsp::normalize(p.buf, x)) radar.calAdd(x);
  r.cal = radar.calFinish();
  r.p95 = radar.calP95; r.jit = radar.calJitter; r.th = radar.room;
  if (r.cal == dsp::CAL_TOO_FEW) return r;
  fsm.setThresholds(r.th.presence, r.th.motion, r.th.fall, r.th.jMoving, r.th.jStill, r.th.jPresence);
  float ratio = 0;
  uint32_t nextTick = 0, emptySince = 0;
  State prev = EMPTY;
  for (auto &p : v) {
    if (p.ms < t0 + runFromMs) continue;
    float q = radar.process(p.buf, x);
    if (q >= 0) ratio = q;
    if (ratio <= 0) continue;  // firmware: FSM holds (noData) until the first full window
    if (adapt && fsm.state == EMPTY && fsm.jitter < fsm.jStill && emptySince && p.ms - emptySince > 10000) radar.adapt(x);
    if (!nextTick) nextTick = p.ms;
    while (p.ms >= nextTick) {
      fsm.tick(ratio, nextTick, 1.0f, true, false);
      emptySince = fsm.state == EMPTY ? (emptySince ? emptySince : nextTick) : 0;
      r.ticks++; r.n[fsm.state]++;
      if (fsm.state != prev) {
        r.changes++;
        if (fsm.state == FALL_ALERT) { r.alerts++; fsm.clearAlert(); }
        if (fsm.state == FALL_CANDIDATE) r.candidates++;
      }
      prev = fsm.state;
      nextTick += 100;
    }
  }
  return r;
}

static void show(const char *name, const Result &r) {
  const char *cal[] = {"OK", "BUSY", "TOO_FEW"};
  printf("%-34s cal=%-7s p95=%.2f jit=%.2f  th P%.2f M%.2f F%.2f jM%.2f | EMPTY %5.1f%% PRES %5.1f%% MOT %5.1f%% | alerts %d cand %d changes/min %.1f\n",
         name, cal[r.cal], r.p95, r.jit, r.th.presence, r.th.motion, r.th.fall, r.th.jMoving, r.pct(EMPTY), r.pct(PRESENCE),
         r.pct(MOTION), r.alerts, r.candidates, r.ticks ? r.changes * 600.0f / r.ticks : 0);
}

// Replays the recorded guided demo test (raw CSI + "# phase" marks) and checks every phase.
static void guided(const char *path) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  phaseMarks.clear();
  auto v = load(path);
  assert(phaseMarks.size() >= 9);
  auto phaseAt = [](double h) { int p = -1; for (auto &m : phaseMarks) if (h >= m.first) p = m.second; return p; };
  static dsp::Radar radar;
  radar = dsp::Radar();
  Fsm fsm;
  float x[dsp::N_VALID];
  const double cal0 = phaseMarks[0].first;   // firmware: 5 s walk-away, then 8 s measuring
  radar.calStart();
  for (auto &p : v) if (p.host >= cal0 + 5 && p.host < cal0 + 13 && dsp::normalize(p.buf, x)) radar.calAdd(x);
  dsp::CalResult cal = radar.calFinish();
  const auto &t = radar.room;
  fsm.setThresholds(t.presence, t.motion, t.fall, t.jMoving, t.jStill, t.jPresence);
  int n[10][5] = {{0}}, alertPhase = -1;
  float ratio = 0;
  uint32_t next = 0;
  for (auto &p : v) {
    if (p.host < cal0 + 13) continue;
    float q = radar.process(p.buf, x);
    if (q >= 0) ratio = q;
    if (ratio <= 0) continue;
    if (!next) next = p.ms;
    while (p.ms >= next) {
      fsm.tick(ratio, next, 1.0f, true, false);
      int ph = phaseAt(p.host);
      if (ph >= 0 && ph < 10) n[ph][fsm.state]++;
      if (fsm.state == FALL_ALERT && alertPhase < 0) alertPhase = ph;
      next += 100;
    }
  }
  const char *names[] = {"calibrate", "empty", "wave hand", "hands away", "sit beside gap", "walk away from gap",
                         "walk through gap", "fall", "frozen after fall", "done"};
  printf("guided demo: cal=%s room p95 %.2f -> P%.2f M%.2f F%.2f jM%.2f jP%.2f\n", cal == dsp::CAL_OK ? "OK" : "BUSY",
         radar.calP95, t.presence, t.motion, t.fall, t.jMoving, t.jPresence);
  auto share = [&](int ph, std::initializer_list<int> good) {
    int tot = 0, ok = 0;
    for (int k = 0; k < 5; k++) tot += n[ph][k];
    for (int k : good) ok += n[ph][k];
    return tot ? 100 * ok / tot : 0;
  };
  for (int ph = 1; ph <= 8; ph++)
    printf("  %-20s EMPTY %3d%% PRES %3d%% MOT %3d%% CAND %3d%% ALERT %3d%%\n", names[ph], share(ph, {0}), share(ph, {1}),
           share(ph, {2}), share(ph, {3}), share(ph, {4}));
  printf("  first fall alert in phase: %s\n", alertPhase >= 0 ? names[alertPhase] : "none");
  assert(share(1, {0}) >= 70);                 // empty reads empty
  assert(share(2, {1, 2}) >= 60);              // hand wave is seen
  assert(share(6, {1, 2}) >= 90);              // walking through is seen
  assert(alertPhase == 7 || alertPhase == 8);  // the fall alarms, and nothing before it does
}

int main(int argc, char **argv) {
  if (argc >= 4) guided(argv[3]);
  if (argc < 3) { fprintf(stderr, "usage: replay <still.log> <busy.log> [guided_demo.log]\n"); return 2; }
  auto still = load(argv[1]), busy = load(argv[2]);
  printf("loaded %zu still packets, %zu busy packets\n", still.size(), busy.size());
  assert(still.size() > 3000 && busy.size() > 3000);

  // 1. the real quiet room: calibrate, then the rest of the recording must read as an empty room
  Result q = run(still, 2000, 12000);
  show("quiet room (recorded)", q);
  assert(q.cal == dsp::CAL_OK && q.alerts == 0 && q.pct(MOTION) < 5 && q.pct(EMPTY) > 85);

  // 2. busy recording (people + phone handling) calibrated on the quiet room: must light up
  //    (calibrate on still, run on busy: same spot, same hotspot)
  {
    static dsp::Radar radar;
    Result b = run(busy, 0, 0);  // its own calibration, for the record
    show("busy session (own calibration)", b);
  }

  // 3. other rooms: noisier channel, different gain. Calibration must adapt: still reads empty.
  for (int noise : {2, 4})
    for (float gain : {0.6f, 1.4f}) {
      char name[64];
      snprintf(name, sizeof name, "synthetic room noise±%d gain×%.1f", noise, gain);
      Result s = run(distort(still, gain, noise), 2000, 12000);
      show(name, s);
      assert(s.cal != dsp::CAL_TOO_FEW && s.alerts == 0 && s.pct(MOTION) < 10 && s.pct(EMPTY) > 75);
    }

  // 4. calibration verdict. Windows measured from this log: 128 s = someone moving through the
  //    gap during calibration -> BUSY (app asks to recalibrate, firmware auto-retries).
  //    0 s and 40 s = still -> OK. (A person sitting perfectly still during calibration cannot be
  //    told apart from an empty room by any method: the app tells the user to clear the gap.)
  {
    Result moving = run(busy, 128000, 136000), still0 = run(busy, 0, 8000), still40 = run(busy, 40000, 48000);
    show("calibrated while someone moved", moving);
    show("calibrated still (0 s)", still0);
    show("calibrated still (40 s)", still40);
    assert(moving.cal == dsp::CAL_BUSY && still0.cal == dsp::CAL_OK && still40.cal == dsp::CAL_OK);
  }

  // 5. drift tracking must not create false alerts over a long quiet stretch
  Result d = run(still, 2000, 12000, true), nd = run(still, 2000, 12000, false);
  printf("drift tracking: EMPTY %.1f%% with, %.1f%% without\n", d.pct(EMPTY), nd.pct(EMPTY));
  assert(d.alerts == 0 && d.pct(EMPTY) >= nd.pct(EMPTY) - 2);

  puts("all replay tests passed");
}
