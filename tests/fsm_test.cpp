// Host test for include/fsm.h:  g++ -std=c++17 -Iinclude tests/fsm_test.cpp -o /tmp/fsm_test && /tmp/fsm_test [ratio logs...]
#include "fsm.h"
#include "panel.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

static uint32_t seed = 42;
static float noise(float a) { seed = seed * 1664525u + 1013904223u; return a * (((seed >> 8) & 0xFFFF) / 32768.0f - 1.0f); }

struct Run { int alerts = 0, candidates = 0, motion = 0; State last = EMPTY; uint32_t firstAlertMs = 0; };

// feed f(t_ms) at 10 Hz for dur_ms, starting at t0
static uint32_t feed(Fsm &m, Run &run, uint32_t t0, uint32_t dur, std::function<float(uint32_t)> f,
                     float sens = 1, bool fallGuard = true, bool quiet = false) {
  for (uint32_t t = t0; t < t0 + dur; t += 100) {
    m.tick(f(t - t0), t, sens, fallGuard, quiet);
    if (m.state == FALL_ALERT && run.last != FALL_ALERT) { run.alerts++; if (!run.firstAlertMs) run.firstAlertMs = t; }
    if (m.state == FALL_CANDIDATE && run.last != FALL_CANDIDATE) run.candidates++;
    if (m.state == MOTION) run.motion++;
    run.last = m.state;
  }
  return t0 + dur;
}

int main(int argc, char **argv) {
  {
    Fsm m;
    assert(!lampOn(100, 0, true));
    assert(!lampOn(101, 100, false));
    assert(lampOn(10099, 100, true) && !lampOn(10100, 100, true));
    assert(lampOn(50, UINT32_MAX - 100, true));
    assert(!strcmp(panelStatus(m, true, false, true), "CALIBRATING"));
    assert(!strcmp(panelStatus(m, false, true, true), "CAL FAILED"));
    assert(!strcmp(panelStatus(m, false, false, true), "NO CSI"));
    m.testAlarm();
    assert(!strcmp(panelStatus(m, false, false, true), "TEST ALARM"));
    m.test = false;
    assert(!strcmp(panelStatus(m, false, false, true), "FALL ALERT"));
  }
  auto calm = [](float lvl) { return [lvl](uint32_t) { return lvl + noise(0.08f); }; };
  // a body moving hard in the link (walking through, falling): high level AND high jitter
  auto fallMove = [](uint32_t s) { return 4.8f + 1.6f * sinf(s / 70.0f); };
  auto busy = [](uint32_t t) { return 2.8f + 1.2f * sinf(t / 300.0f) + noise(1.4f); };   // crowd / heavy activity, peaks > 3.5

  { // 1. empty room stays empty
    Fsm m; Run r; feed(m, r, 0, 20000, calm(1.0f));
    assert(m.state == EMPTY && r.alerts == 0 && r.motion == 0);
    puts("ok  empty room stays EMPTY");
  }
  { // 2. the reported bug: heavy activity touching the red line, then sudden silence -> no fall
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 5000, calm(1.0f));
    t = feed(m, r, t, 20000, busy);
    feed(m, r, t, 15000, calm(1.3f));
    assert(r.alerts == 0 && r.candidates == 0);
    puts("ok  busy activity then silence: no FALL_ALERT, no FALL_CANDIDATE");
  }
  { // 3. the other report: active motion must not show "possible fall"
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 5000, calm(1.0f));
    feed(m, r, t, 40000, busy);
    assert(r.candidates == 0 && r.alerts == 0 && r.motion > 300);
    puts("ok  40 s of heavy motion: MOTION only, never FALL_CANDIDATE");
  }
  { // 4. real fall: calm, one sharp spike, then a still person on the floor (level stays raised)
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 6000, calm(1.0f));
    t = feed(m, r, t, 3000, fallMove);
    feed(m, r, t, 12000, calm(4.0f));
    assert(r.alerts == 1 && r.candidates == 1);
    assert(r.firstAlertMs > t + 4000 && r.firstAlertMs < t + 8000);
    printf("ok  isolated spike + stillness -> FALL_ALERT %.1f s after the spike ended\n", (r.firstAlertMs - t) / 1000.0);
  }
  { // 5. spike, then the person gets up and keeps moving -> cancelled
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 6000, calm(1.0f));
    t = feed(m, r, t, 800, fallMove);
    t = feed(m, r, t, 1500, calm(1.5f));
    feed(m, r, t, 10000, busy);
    assert(r.alerts == 0);
    puts("ok  spike then movement resumes: no alert");
  }
  { // 6. alarm latches until cleared, then normal again
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 6000, calm(1.0f));
    t = feed(m, r, t, 800, fallMove);
    t = feed(m, r, t, 8000, calm(4.0f));
    assert(m.state == FALL_ALERT);
    t = feed(m, r, t, 5000, busy);
    assert(m.state == FALL_ALERT);
    m.clearAlert(); r.last = EMPTY;
    feed(m, r, t, 5000, calm(1.0f));
    assert(m.state == EMPTY && r.alerts == 1);
    puts("ok  alert latches, clears to EMPTY");
  }
  { // 7. touching the phone (quiet window) never starts a fall
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 6000, calm(1.0f));
    t = feed(m, r, t, 800, fallMove, 1, true, true);
    feed(m, r, t, 10000, calm(1.0f));
    assert(r.alerts == 0);
    puts("ok  spike during quiet window ignored");
  }
  { // 8. security mode never raises falls; sensitivity scales thresholds
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 6000, calm(1.0f), 1, false);
    t = feed(m, r, t, 800, fallMove, 1, false);
    feed(m, r, t, 10000, calm(1.0f), 1, false);
    assert(r.alerts == 0);
    Fsm m2; Run r2; feed(m2, r2, 0, 10000, calm(1.9f), 1.5f);   // 1.9 < 1.6*1.5
    assert(m2.state == EMPTY);
    puts("ok  security mode: no fall logic; sensitivity scales thresholds");
  }
  { // 10. a fall in progress survives a phone tap (quiet window), but not a data dropout
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 6000, calm(1.0f));
    t = feed(m, r, t, 800, fallMove);
    t = feed(m, r, t, 2500, calm(4.0f));
    t = feed(m, r, t, 1500, busy, 1, true, true);          // caregiver taps Mute: phone jiggles
    t = feed(m, r, t, 3500, calm(4.0f), 1, true, true);    // rest of the firmware's 5 s quiet window
    feed(m, r, t, 6000, calm(4.0f));
    assert(r.alerts == 1);
    Fsm m2; Run r2; t = feed(m2, r2, 0, 6000, calm(1.0f));
    t = feed(m2, r2, t, 800, fallMove);
    t = feed(m2, r2, t, 2000, calm(4.0f));
    m2.noData();                                           // hotspot screen off: frozen ratio
    feed(m2, r2, t, 8000, calm(4.0f));                     // data back, person still: no stale spike
    assert(r2.alerts == 0);
    puts("ok  tap during fall keeps it; data dropout drops it");
  }
  { // 11. a signal sitting on the motion threshold must not flap the state (timeline spam)
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 5000, calm(4.0f));
    int changes = 0; State prev = m.state;
    for (int i = 0; i < 600; i++, t += 100) {               // 60 s alternating either side of T_MOTION
      m.tick(i % 2 ? 2.4f : 2.8f, t, 1, false, false);
      if (m.state != prev) { changes++; prev = m.state; }
    }
    assert(changes <= 2);
    printf("ok  threshold-hugging signal: %d state changes in 60 s (hysteresis + 1.5 s dwell)\n", changes);
  }
  { // 12. walk through the gap, then stand/sit still BESIDE it (level 2.5, measured): not a fall
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 5000, calm(1.0f));
    t = feed(m, r, t, 6000, fallMove);
    feed(m, r, t, 15000, calm(2.5f));
    assert(r.alerts == 0);
    puts("ok  walk then stand still beside the gap: no alert");
  }
  { // 13. the demo as measured: walk through, drop, lie frozen in the link (level 5.3, jitter ~0.15)
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 5000, calm(1.0f));
    t = feed(m, r, t, 20000, fallMove);
    feed(m, r, t, 15000, [](uint32_t) { return 5.3f + noise(0.3f); });
    assert(r.alerts == 1 && r.firstAlertMs > t + 4000 && r.firstAlertMs < t + 9000);
    printf("ok  demo fall after walking -> FALL_ALERT %.1f s after freezing\n", (r.firstAlertMs - t) / 1000.0);
  }
  { // 14. hand wave: small level, gentle jitter -> at least PRESENCE
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 5000, calm(1.0f));
    int present = 0;
    for (int i = 0; i < 150; i++, t += 100) { m.tick(1.5f + 0.25f * sinf(i * 1.3f), t, 1, true, false); present += m.state != EMPTY; }
    assert(present > 100);
    printf("ok  hand wave reads PRESENCE/MOTION %d%% of the time\n", present * 100 / 150);
  }
  { // 15. phone picked up and put down mid-candidate (measured false alarm): app reports it, no alert
    Fsm m; Run r; uint32_t t = feed(m, r, 0, 5000, calm(1.0f));
    t = feed(m, r, t, 4000, fallMove);
    t = feed(m, r, t, 2500, [](uint32_t) { return 3.9f + noise(0.05f); });   // new plateau, dead still
    m.phoneMoved();
    feed(m, r, t, 10000, [](uint32_t) { return 3.9f + noise(0.05f); }, 1, true, true);
    assert(r.alerts == 0);
    puts("ok  phone moved: pending fall dropped, no alert");
  }
  { // 9. self-test alarm is flagged as test and clears
    Fsm m; m.testAlarm(); assert(m.state == FALL_ALERT && m.test); m.clearAlert(); assert(!m.test && m.state == EMPTY);
    puts("ok  test alarm flagged and clears");
  }
  // replay real ratio logs (lines "<t> ratio:x,...")
  for (int a = 1; a < argc; a++) {
    FILE *f = fopen(argv[a], "r"); if (!f) continue;
    Fsm m; Run r; char line[512]; double t; float x;
    while (fgets(line, sizeof line, f)) {
      char *p = strstr(line, "ratio:"); if (!p || sscanf(line, "%lf", &t) != 1 || sscanf(p, "ratio:%f", &x) != 1) continue;
      m.tick(x, (uint32_t)(t * 1000), 1, true, false);
      if (m.state == FALL_ALERT && r.last != FALL_ALERT) { r.alerts++; printf("    alert at %.1f s\n", t); }
      if (m.state == FALL_CANDIDATE && r.last != FALL_CANDIDATE) { r.candidates++; printf("    candidate at %.1f s\n", t); }
      r.last = m.state;
    }
    fclose(f);
    printf("log %s: %d alerts, %d candidates\n", argv[a], r.alerts, r.candidates);
  }
  puts("all fsm tests passed");
}
