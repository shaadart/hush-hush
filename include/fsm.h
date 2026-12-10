#pragma once
// Room-state machine. Pure C++ (no Arduino) so test/fsm_test.cpp can replay it on a laptop.
// Fed at 10 Hz with the codebook ratio (activity / empty-room baseline).
//   level  = ratio          -> is someone changing the channel (presence)
//   jitter = std of the last 1 s of ratio -> is someone moving
// Measured (guided demo test): empty jitter p90 0.15, hand wave p50 0.19, walking 0.52,
// frozen on the floor in the gap: level 5.3 with jitter p50 0.14; sitting beside the gap: level 2.5.
// Fall = big activity, then within 2.5 s a body lying still IN the link (level near the fall line)
// for 5 s. Busy-then-quiet crowds fail the level test; people pausing fail the 2.5 s/level tests.
#include <math.h>
#include <stdint.h>

enum State { EMPTY, PRESENCE, MOTION, FALL_CANDIDATE, FALL_ALERT };

struct Fsm {
  // thresholds at sensitivity 1.0 (all scale with sens). Defaults = lab room; calibration
  // raises them for restless rooms (see dsp::Radar::measureRoom).
  float tPresence = 1.6f, tMotion = 2.6f, tFall = 3.5f, jMoving = 0.32f, jStill = 0.22f, jPresence = 0.17f;
  void setThresholds(float p, float m, float f, float jm, float js, float jp = 0.17f) {
    tPresence = p; tMotion = m; tFall = f; jMoving = jm; jStill = js; jPresence = jp;
  }
  static constexpr uint32_t FALL_STILL_MS = 5000;   // stillness needed after the spike
  static constexpr uint32_t ABRUPT_MS = 2500;       // stillness must begin this soon after the big activity
  static constexpr uint32_t CANDIDATE_MS = 2000;    // show "possible fall" only after 2 s of stillness
  static constexpr int N = 40;                      // 4 s of history at 10 Hz
  static constexpr uint32_t MIN_DWELL_MS = 1500;    // EMPTY/PRESENCE/MOTION must hold this long: no flapping

  State state = EMPTY;
  float jitter = 0;
  bool test = false;                                // alert raised by the self-test, not by sensing
  uint32_t lastPresenceMs = 0;

  void reset() { shown = EMPTY; shownAt = 0; state = EMPTY; bigAt = stillSince = 0; test = false; count = 0; idx = 0; }
  void clearAlert() { state = EMPTY; bigAt = stillSince = 0; test = false; }
  void testAlarm() { state = FALL_ALERT; test = true; }
  // The phone (= transmitter) was physically moved: the whole channel changed, which looks exactly
  // like "big movement, then something lying still". Drop any fall in progress.
  void phoneMoved() { bigAt = stillSince = 0; if (state == FALL_CANDIDATE) state = shown; }
  // no fresh CSI: a frozen ratio would read as perfect stillness, so drop any fall in progress
  void noData() {
    bigAt = stillSince = 0; count = 0; idx = 0; jitter = 0;
    if (state != FALL_ALERT) state = EMPTY;
  }

  // quiet: someone just touched the phone (= transmitter). Blocks NEW spikes only; a fall already
  // in progress keeps counting (a caregiver tapping Mute must not cancel it).
  void tick(float r, uint32_t now, float sens, bool fallGuard, bool quiet) {
    push(r);
    jitter = stdLast(10);
    if (state == FALL_ALERT) return;                // latched until cleared

    const float tP = tPresence * sens, tM = tMotion * sens, tF = tFall * sens;
    const float jM = jMoving * sens, jS = jStill * sens, jP = jPresence * sens;
    // MOTION = moving (jitter); PRESENCE = the channel is changed (level) or gently disturbed (jitter).
    // Hysteresis: entering needs the threshold, leaving needs a margin below it.
    const bool moving = shown == MOTION ? jitter >= 0.75f * jM : jitter >= jM;
    const bool present = shown == EMPTY ? (r >= tP || jitter >= jP) : (r >= 0.9f * tP || jitter >= 0.8f * jP);
    State raw = moving ? MOTION : present ? PRESENCE : EMPTY;
    if (raw != EMPTY) lastPresenceMs = now ? now : 1;
    if (raw != shown && now - shownAt >= MIN_DWELL_MS) { shown = raw; shownAt = now; }
    const State base = shown;

    if (!fallGuard) { bigAt = stillSince = 0; state = base; return; }

    if (jitter >= jM && r >= tM && !quiet) bigAt = now ? now : 1;   // big body movement in the zone
    const float lying = 0.9f * tF;                                  // level of a body lying in the link
    if (!stillSince) {
      if (!quiet && bigAt && now - bigAt <= ABRUPT_MS && jitter < jS && r >= lying) {
        stillSince = now ? now : 1;
        jSum = 0; rSum = 0; nStill = 0;
      }
    } else if (!quiet && (jitter >= jM || r < 0.8f * lying)) {
      stillSince = 0;                                               // moved again, or left the link
    } else {
      if (!quiet) { jSum += jitter; rSum += r; nStill++; }          // phone handling: neither counts nor cancels
      if (now - stillSince >= FALL_STILL_MS) {
        const bool still = nStill && jSum / nStill <= jS && rSum / nStill >= lying;
        stillSince = 0;
        if (still) { state = FALL_ALERT; test = false; return; }
      } else if (now - stillSince >= CANDIDATE_MS) {
        state = FALL_CANDIDATE;
        return;
      }
    }
    state = base;
  }

 private:
  float hist[N] = {0};
  int idx = 0, count = 0;
  uint32_t bigAt = 0, stillSince = 0, shownAt = 0;
  float jSum = 0, rSum = 0;
  int nStill = 0;
  State shown = EMPTY;

  void push(float r) { hist[idx] = r; idx = (idx + 1) % N; if (count < N) count++; }
  float at(int ago) const { return hist[(idx - 1 - ago + 2 * N) % N]; }  // ago=0 is newest
  float stdLast(int n) const {
    if (count < 2) return 0;
    if (n > count) n = count;
    float m = 0, v = 0;
    for (int i = 0; i < n; i++) m += at(i);
    m /= n;
    for (int i = 0; i < n; i++) v += (at(i) - m) * (at(i) - m);
    return sqrtf(v / n);
  }
};
