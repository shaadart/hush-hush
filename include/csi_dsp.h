#pragma once
// CSI signal processing + calibration. Pure C++ (no Arduino) so tests/replay_test.cpp can run the
// exact firmware pipeline on recorded raw CSI.
//
// Measured on real hardware: the hotspot phone switches between ~4-8 distinct channel "shapes"
// packet to packet (TX antenna/chain switching), which buries motion in a plain std metric.
// So calibration learns a codebook of empty-room shapes (k-means), and each packet is scored by
// its distance to the nearest shape. A body in the link changes every shape -> distance rises.
//
// Room-adaptive calibration: besides the codebook and baseline, calibration measures how restless
// this room's signal is (p95 level and 1 s jitter of the ratio while "empty") and scales the
// state thresholds from that, so a noisy room or a busy venue does not sit on the alarm line.
#include <math.h>
#include <stdint.h>
#include <string.h>

namespace dsp {

constexpr int N_SUB = 64;      // LLTF subcarriers in the CSI buffer (imag, real int8 pairs)
constexpr int N_VALID = 52;    // data subcarriers: indices 1..26 and 38..63
constexpr int K = 8;           // codebook templates
constexpr int WIN = 40;        // sliding mean, packets
constexpr int CAL_MAX = 800;   // calibration packets kept (~8 s at 100 pps)
constexpr int CAL_MIN = 150;   // fewer than this: calibration fails
constexpr float BUSY_P95 = 2.0f;  // holdout p95 above this: someone moved during calibration

enum CalResult { CAL_OK, CAL_BUSY, CAL_TOO_FEW };

// Per-room thresholds (before the user's sensitivity scaling)
struct RoomThresholds {
  float presence = 1.6f, motion = 2.6f, fall = 3.5f, jMoving = 0.32f, jStill = 0.22f, jPresence = 0.15f;
};

inline int validIdx(int i) { return i < 26 ? i + 1 : i + 12; }

// Normalized amplitude vector; false if the packet looks empty.
inline bool normalize(const int8_t *buf, float *x) {
  float mean = 0;
  for (int i = 0; i < N_VALID; i++) {
    int k = validIdx(i);
    float im = buf[2 * k], re = buf[2 * k + 1];  // ESP32 order: imaginary, real
    x[i] = sqrtf(re * re + im * im);
    mean += x[i];
  }
  mean /= N_VALID;
  if (mean < 1) return false;
  for (int i = 0; i < N_VALID; i++) x[i] /= mean;  // removes AGC gain changes
  return true;
}

struct Radar {
  float cb[K][N_VALID];
  float resid[N_VALID] = {0};  // |x - nearest template| of the last packet (phone heatmap)
  bool haveCodebook = false;
  float baseline = 0;
  RoomThresholds room;
  float calP95 = 0, calJitter = 0;  // how restless the room was during calibration
  uint32_t calN = 0;

  void calStart() { calN = 0; }
  void calAdd(const float *x) {
    if (calN >= CAL_MAX) return;
    for (int i = 0; i < N_VALID; i++) {
      float v = x[i] * 64;
      calBuf[calN][i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
    calN++;
  }

  CalResult calFinish() {
    if (calN < CAL_MIN) return CAL_TOO_FEW;  // keep any previous codebook
    // 1. Holdout: learn on the first half, score the second half out-of-sample, exactly as live
    //    scoring works. A still room gives ~1.0-1.4; movement during calibration makes the
    //    halves disagree, which an in-sample check cannot see (k-means just learns the motion).
    const uint32_t half = calN / 2;
    kmeans(0, half);
    const float baseA = meanDist(0, half);
    static float d[CAL_MAX];
    float v[N_VALID];
    for (uint32_t n = half; n < calN; n++) { unpack(n, v); d[n - half] = nearest(v, false); }
    measureRoom(d, calN - half, baseA);
    // 2. Final codebook and baseline from all packets.
    kmeans(0, calN);
    haveCodebook = true;
    baseline = meanDist(0, calN);
    resetWindow();
    return calP95 > BUSY_P95 ? CAL_BUSY : CAL_OK;
  }

  // Score one packet. Returns the windowed ratio (distance / baseline), or -1 while not ready.
  float process(const int8_t *buf, float *x) {
    if (!normalize(buf, x) || !haveCodebook) return -1;
    lastD = nearest(x, true);
    if (winCount == WIN) winSum -= winBuf[winIdx];
    winBuf[winIdx] = lastD;
    winSum += lastD;
    winIdx = (winIdx + 1) % WIN;
    if (winCount < WIN) { winCount++; return -1; }
    return (float)(winSum / WIN) / baseline;
  }

  // Drift tracking: call only while the room is confidently empty and still. Pulls the nearest
  // template a tiny step toward the current shape (time constant ~20 s at 100 pps), so slow
  // changes (a door, a chair, temperature) do not build up into false presence.
  void adapt(const float *x) {
    if (!haveCodebook) return;
    const float a = 0.0005f;
    float *t = cb[lastK];
    for (int i = 0; i < N_VALID; i++) t[i] += a * (x[i] - t[i]);
  }

  void resetWindow() { winSum = 0; winIdx = 0; winCount = 0; }

 private:
  uint8_t calBuf[CAL_MAX][N_VALID];  // normalized amplitudes x64 during calibration
  float winBuf[WIN] = {0};
  double winSum = 0;
  int winIdx = 0, winCount = 0, lastK = 0;
  float lastD = 0;

  float nearest(const float *x, bool keep) {
    float best = 1e9f;
    int bk = 0;
    for (int k = 0; k < K; k++) {
      float d = 0;
      for (int i = 0; i < N_VALID; i++) d += fabsf(x[i] - cb[k][i]);
      if (d < best) { best = d; bk = k; }
    }
    if (keep) {
      lastK = bk;
      for (int i = 0; i < N_VALID; i++) resid[i] = fabsf(x[i] - cb[bk][i]);
    }
    return best / N_VALID;
  }

  void unpack(uint32_t n, float *v) const { for (int i = 0; i < N_VALID; i++) v[i] = calBuf[n][i] / 64.0f; }
  float meanDist(uint32_t a, uint32_t b) {
    double sum = 0;
    float v[N_VALID];
    for (uint32_t n = a; n < b; n++) { unpack(n, v); sum += nearest(v, false); }
    float m = (float)(sum / (b - a));
    return m < 1e-4f ? 1e-4f : m;
  }

  void kmeans(uint32_t a, uint32_t b) {
    const uint32_t cnt0 = b - a;
    for (int k = 0; k < K; k++)
      for (int i = 0; i < N_VALID; i++) cb[k][i] = calBuf[a + (k * cnt0) / K][i] / 64.0f;
    static uint8_t label[CAL_MAX];
    static float acc[K][N_VALID];
    for (int it = 0; it < 20; it++) {
      int cnt[K] = {0};
      memset(acc, 0, sizeof(acc));
      for (uint32_t n = a; n < b; n++) {
        float best = 1e9f;
        for (int k = 0; k < K; k++) {
          float d = 0;
          for (int i = 0; i < N_VALID; i++) d += fabsf(calBuf[n][i] / 64.0f - cb[k][i]);
          if (d < best) { best = d; label[n] = k; }
        }
        cnt[label[n]]++;
        for (int i = 0; i < N_VALID; i++) acc[label[n]][i] += calBuf[n][i] / 64.0f;
      }
      for (int k = 0; k < K; k++)
        if (cnt[k]) for (int i = 0; i < N_VALID; i++) cb[k][i] = acc[k][i] / cnt[k];
    }
  }

  // Replays the live pipeline over held-out packets: 40-packet mean ratio, sampled every
  // 10 packets (~10 Hz), then p95 level and median 1 s jitter. Thresholds scale from those, never
  // below the defaults measured in the lab room.
  void measureRoom(const float *d, uint32_t nd, float base) {
    static float w[CAL_MAX / 10 + 1], jit[CAL_MAX / 10 + 1];
    int nw = 0;
    double s = 0;
    for (uint32_t n = 0; n < nd; n++) {
      s += d[n];
      if (n >= (uint32_t)WIN) s -= d[n - WIN];
      if (n + 1 >= (uint32_t)WIN && (n % 10) == 0) w[nw++] = (float)(s / WIN) / base;
    }
    int nj = 0;
    for (int i = 9; i < nw; i++) {
      float m = 0, v = 0;
      for (int j = i - 9; j <= i; j++) m += w[j];
      m /= 10;
      for (int j = i - 9; j <= i; j++) v += (w[j] - m) * (w[j] - m);
      jit[nj++] = sqrtf(v / 10);
    }
    calP95 = pct(w, nw, 0.95f);
    calJitter = nj ? pct(jit, nj, 0.5f) : 0;
    RoomThresholds def, t;
    t.presence = fmaxf(def.presence, calP95 * 1.25f);
    t.motion = fmaxf(def.motion, t.presence * 1.6f);
    t.fall = fmaxf(def.fall, t.motion * 1.35f);
    t.jMoving = fmaxf(def.jMoving, calJitter * 3.0f);
    t.jStill = fmaxf(def.jStill, calJitter * 2.0f);
    t.jPresence = fmaxf(def.jPresence, calJitter * 1.65f);
    // cap at 1.5x the lab defaults: a calibration spoiled by movement must not leave the radar deaf
    t.presence = fminf(t.presence, def.presence * 1.5f);
    t.motion = fminf(t.motion, def.motion * 1.5f);
    t.fall = fminf(t.fall, def.fall * 1.5f);
    t.jMoving = fminf(t.jMoving, def.jMoving * 1.5f);
    t.jStill = fminf(t.jStill, def.jStill * 1.5f);
    t.jPresence = fminf(t.jPresence, def.jPresence * 1.5f);
    if (t.jStill > 0.75f * t.jMoving) t.jStill = 0.75f * t.jMoving;
    room = t;
  }

  static float pct(float *a, int n, float p) {  // partial insertion sort is fine at n <= 80
    if (n <= 0) return 0;
    for (int i = 1; i < n; i++)
      for (int j = i; j > 0 && a[j - 1] > a[j]; j--) { float t = a[j]; a[j] = a[j - 1]; a[j - 1] = t; }
    int idx = (int)(p * (n - 1) + 0.5f);
    return a[idx];
  }
};

}  // namespace dsp
