// Full present streams with independent fixed interval/pressure/workload inputs.
#include "nvn_vk_land_auto.h"
#include "../native/gfx_plat/flag_cache.h"
#include <stdio.h>
#define CHECK(x)                                      \
  do {                                                \
    if (!(x)) {                                       \
      fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); \
      return 1;                                       \
    }                                                 \
  } while (0)
#include "nvk_land_auto_fixture.h"

static int session_logs(int stop_at) {
  memset(&g, 0, sizeof g);
  g.land_auto = g.land_readback = 1;
  lines = 0;
  uint64_t now = LA_SECOND, draws = 0;
  for (unsigned i = 0; i < 70; i++) {
    now += LA_SECOND;
    nvn_gpu_land_auto_present(now, 1, 1, 0, 1, 1.0 / 60);
  }
  CHECK(!lines && g.land_trial.qualified == 0 && !g.land_trial.mode);
  now += 6 * LA_SECOND;
  for (int i = 0; i < 2000 && g.land_trial.qualified < stop_at; i++) {
    int on = g.land_trial.mode;
    now += on ? 40000000 : 50000000;
    draws += 100;
    g.land_trial.counts.bytes += 100;
    if (on) {
      g.land_trial.counts.staged++;
      g.land_trial.counts.staged_bytes += 100;
    }
    land_auto_check_gap_locked(now);
    nvn_gpu_land_auto_present(now, 1, 1, draws, 1, 1.0 / 60);
  }
  CHECK(g.land_trial.qualified == stop_at);
  if (stop_at == LA_WINDOWS) {
    CHECK(lines == 1 && strstr(decision, "phase=lock mode=1 reason=paired_gain"));
  } else {
    CHECK(!lines && g.land_trial.mode == (stop_at == LA_WARM));  // Zero samples, or a provisional on-window.
  }
  uint64_t locked = g.land_trial.decision_boottime_ns;
  nvn_vk_land_auto_report_exit();
  unsigned after_exit = lines;
  land_auto_exit_locked();
  CHECK(lines == after_exit && lines == (stop_at == LA_WINDOWS ? 2u : 1u));
  const char* stamp = strstr(decision, " decision_boottime_ns=");
  CHECK(stamp && strtoull(stamp + strlen(" decision_boottime_ns="), NULL, 10) == g.land_trial.decision_boottime_ns);
#ifdef CLOCK_BOOTTIME
  CHECK(g.land_trial.decision_boottime_ns > 0);
#endif
  if (stop_at == LA_WINDOWS) {
    CHECK(strstr(decision, "phase=exit mode=1 reason=paired_gain") &&
          strstr(decision, "qualified_windows=11 ") && strstr(decision, "w8R1=125/") &&
          locked == g.land_trial.decision_boottime_ns);
  } else {
    CHECK(strstr(decision, "phase=exit mode=0 reason=insufficient_samples") &&
          strstr(decision, stop_at ? "qualified_windows=7 " : "qualified_windows=0 ") && !g.land_trial.mode);
  }
  return 0;
}
enum interrupt { NONE, ELIGIBLE, NO_DRAW, SPARSE, GAP, STALE_EPOCH, BOUNDARY_BYTES, THERMAL };
static int direct_only(enum interrupt interruption) {
  memset(&g, 0, sizeof g);
  g.land_auto = g.land_readback = 1;
  lines = thermal = 0;
  uint64_t now = LA_SECOND, draws = 0;
  int expected_window = 10;  // Zero-based index of the eleventh full direct-only window.
  if (interruption != NONE) {
    // A whole eligible, drawless or sparse window at index 10 cannot count.
    expected_window += interruption == ELIGIBLE || interruption == NO_DRAW || interruption == SPARSE ? 11 : 10;
  }
  for (int window = 0; window <= expected_window; window++) {
    int interrupt = window == 10 ? interruption : NONE;
    if (interrupt == GAP)
      now += 5 * LA_SECOND;
    if (interrupt == THERMAL || interrupt == STALE_EPOCH) {
      thermal += interrupt == THERMAL;
      g.land_prior_live = interrupt == STALE_EPOCH;
      nvn_gpu_land_auto_present(++now, 1, 1, draws, 1, 1.0 / 60);
      g.land_prior_live = 0;
    }
    if (interrupt == BOUNDARY_BYTES)
      g.land_trial.counts.bytes += 8192;  // Completed between the previous end and this baseline.
    int intervals = interrupt == SPARSE ? 25 : interrupt == ELIGIBLE ? 150 : 300;
    for (int frame = 0; frame <= intervals; frame++) {
      now += (5 * LA_SECOND + intervals - 1) / intervals;
      draws += interrupt == NO_DRAW ? 0 : 1000;
      g.land_trial.counts.direct++;
      if (interrupt == ELIGIBLE)
        g.land_trial.counts.bytes += 8192;
      nvn_gpu_land_auto_present(now, 1, 1, draws, 1, 1.0 / 60);
    }
    if (window < expected_window)
      CHECK(!lines && !g.land_trial.reason);
    else
      CHECK(lines == 1 && strstr(decision, "phase=lock mode=0 reason=no_completed_staging "));
  }
  CHECK(g.land_trial.qualified == (interruption == ELIGIBLE ? 1 : 0));
  while (now < 1800 * LA_SECOND) {
    now += 16666667;
    nvn_gpu_land_auto_present(now, 1, 1, ++draws, 1, 1.0 / 60);
  }
  CHECK(lines == 1 && !g.land_trial.mode);
  uint64_t locked = g.land_trial.decision_boottime_ns;
  nvn_vk_land_auto_report_exit();
  land_auto_exit_locked();
  CHECK(lines == 2 && strstr(decision, "phase=exit mode=0 reason=no_completed_staging "));
  CHECK(g.land_trial.decision_boottime_ns == locked);
  return 0;
}
// Five seconds of eligible readbacks. Count work at completion as the backend does.
static uint64_t probe_time, probe_draws;
static void probe_start(void) {
  memset(&g, 0, sizeof g);
  g.land_auto = g.land_readback = 1;
  probe_time = LA_SECOND;
  probe_draws = lines = thermal = 0;
}
static void probe_window(unsigned fps, unsigned draws_per_frame, int cap_hz) {
  const uint64_t dt = (LA_SECOND + fps - 1) / fps;
  for (unsigned i = 0; i <= 5 * fps; i++) {
    probe_time += dt;
    probe_draws += draws_per_frame;
    g.land_trial.counts.bytes += 512;
    if (g.land_trial.mode) {
      g.land_trial.counts.staged++;
      g.land_trial.counts.staged_bytes += 512;
    }
    nvn_gpu_land_auto_present(probe_time, 1000, 1000, probe_draws, 1, 1.0 / cap_hz);
  }
}
// Drive the present hook so the short-tail quantile comes from real intervals.
static void tail_present(uint64_t dt) {
  probe_time += dt;
  probe_draws += 100;
  struct la_counts* counts = &g.land_trial.counts;
  counts->bytes += 512;
  if (g.land_trial.mode) {
    counts->staged++;
    counts->staged_bytes += 512;
  }
  nvn_gpu_land_auto_present(probe_time, 1000, 1000, probe_draws, 1, 0.0);
}
static void tail_window(uint64_t spike, uint64_t second) {
  tail_present(1000000);
  if (spike) {
    // 41 complete tail intervals in 999 ms, including one or two long intervals.
    const unsigned regular = second ? 39 : 40;
    const uint64_t dt = (999000000 - spike - second) / regular;
    const uint64_t tail = regular * dt + spike + second;
    for (unsigned i = 0; i < 199; i++)
      tail_present(20000000);
    tail_present(5 * LA_SECOND - tail - 199 * 20000000ull);
    tail_present(spike);
    if (second)
      tail_present(second);
    for (unsigned i = 0; i < regular; i++)
      tail_present(dt);
  } else if (g.land_trial.mode) {
    for (unsigned i = 0; i < 250; i++)
      tail_present(20000000);
  } else {
    // Equal R0 windows. Two 40 ms intervals replace two 25 ms intervals,
    // with two 10 ms intervals keeping the one-second tail at 40 samples.
    for (unsigned i = 0; i < 200; i++)
      tail_present(i == 161 || i == 163 ? 40000000 : i == 160 || i == 162 ? 10000000 : 25000000);
  }
}
static int sampled_single_tail(int spike_window, int finish) {
  probe_start();
  struct la_trial* t = &g.land_trial;
  t->restarts = LA_MAX_RESTARTS - 1;
  for (int i = 0; i < LA_OFF2; i++) {
    CHECK(t->index == i);
    tail_window(i == spike_window ? 94697000 : 0, 0);
  }
  const struct la_window* on = &t->windows[spike_window];
  CHECK(on->frames == 241 && on->m[LA_TAIL_P99] == 94.697);
  CHECK(fabs(on->m[LA_TAIL33] - 1.0 / 41) < 1e-12);
  const int epoch = t->epoch;
  g.land_live_count = 1;
  tail_window(0, 0);
  if (t->reason)
    fprintf(stderr, "single tail: expected R0 resample, got mode=%d reason=%s\n", t->mode, t->reason);
  CHECK(!t->reason && !t->mode && !lines);
  CHECK(t->restarts == LA_MAX_RESTARTS && t->epoch == epoch + 1 && t->index == 0 && !t->qualified);
  CHECK(!t->windows[LA_ON1].frames && !t->noise[LA_TAIL_P99] && g.land_prior_live == 1);
  tail_window(0, 0);
  CHECK(t->index == 0 && !t->qualified && !t->start);  // Old epoch still in flight.
  g.land_live_count = g.land_prior_live = 0;
  if (!finish) {
    nvn_vk_land_auto_report_exit();
    CHECK(!t->mode && lines == 1 && strstr(decision, "phase=exit mode=0 reason=insufficient_samples "));
    return 0;
  }
  for (int i = 0; i < LA_WINDOWS; i++) {
    CHECK(t->index == i && !lines);
    tail_window(0, 0);
  }
  CHECK(t->mode && lines == 1 && strstr(decision, "phase=lock mode=1 reason=paired_gain "));
  CHECK(t->restarts == LA_MAX_RESTARTS && t->qualified == LA_WINDOWS);
  return 0;
}
static int repeated_single_tail(void) {
  probe_start();
  // A new session has two available restarts. The second single-tail episode
  // must close the trial even though the common budget still has one slot.
  for (int trial = 0; trial < 2; trial++) {
    for (int i = 0; i < LA_WINDOWS; i++) {
      CHECK(g.land_trial.index == i && !lines);
      tail_window(i == LA_ON1 ? 94697000 : 0, 0);
    }
    CHECK(g.land_trial.restarts == 1 && !g.land_trial.mode);
    CHECK(lines == (unsigned)trial);
  }
  CHECK(strstr(decision, "phase=lock mode=0 reason=frame_tail "));
  return 0;
}
static int sampled_tail_rejected(void) {
  static const struct {
    const char* name;
    uint64_t first, next, second;
    unsigned restarts;
  } cases[] = {
      {"both-pairs", 94697000, 94697000, 0, 0},
      {"two-spikes", 94697000, 0, 55000000, 0},
      {"long-frame", 104000000, 0, 0, 0},
      {"no-budget", 94697000, 0, 0, LA_MAX_RESTARTS},
  };
  for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
    probe_start();
    struct la_trial* t = &g.land_trial;
    t->restarts = cases[i].restarts;
    for (int window = 0; window < LA_WINDOWS; window++) {
      CHECK(t->index == window && !lines);
      tail_window(window == LA_ON1 ? cases[i].first : window == LA_ON2 ? cases[i].next : 0,
                  window == LA_ON1 ? cases[i].second : 0);
    }
    if (!t->reason)
      fprintf(stderr, "%s: expected lock, got resample\n", cases[i].name);
    CHECK(!t->mode && lines == 1 && strstr(decision, "phase=lock mode=0 reason=frame_tail "));
    CHECK(t->qualified == LA_WINDOWS && t->restarts == cases[i].restarts && !t->tail_resampled);
  }
  return 0;
}
static int menu_then_play(int cap_hz) {
  probe_start();
  for (int i = 0; i < 36; i++) {
    probe_window(i == 5 ? cap_hz - 1 : cap_hz, i == 0 ? 25 : 30, cap_hz);
    CHECK(!lines && !g.land_trial.mode && g.land_trial.qualified == 0);
  }
  CHECK(g.land_trial.capped_windows == 36 && !g.land_trial.restarts);
  for (int i = 0; i < LA_WINDOWS; i++)
    probe_window(g.land_trial.mode ? cap_hz : cap_hz / 2, 1069, cap_hz);
  CHECK(lines == 1 && g.land_trial.mode && !strcmp(g.land_trial.reason, "paired_gain"));
  return 0;
}
static int cap_after_start(void) {
  probe_start();
  for (int i = 0; i < LA_WARM; i++)
    probe_window(20, 100, 60);
  CHECK(g.land_trial.mode && g.land_trial.index == LA_WARM);
  // An interrupted R1 first recovers in R0; a capped recovery must not re-enable it.
  la_discard(&g.land_trial);
  const int epoch = g.land_trial.epoch;
  g.land_live_count = 1;
  probe_window(60, 30, 60);
  CHECK(!g.land_trial.mode && !g.land_trial.recovering && !g.land_trial.index &&
        g.land_trial.restarts == 1 && g.land_trial.epoch > epoch && g.land_prior_live == 1);
  probe_window(20, 100, 60);
  CHECK(!g.land_trial.qualified);  // Old-epoch work still active.
  g.land_live_count = g.land_prior_live = 0;
  for (int i = 0; i < LA_WINDOWS; i++)
    probe_window(20, 100, 60);
  CHECK(lines == 1 && !strcmp(g.land_trial.reason, "fps_within_noise") &&
        strstr(decision, "capped=1 restarts=1 "));
  return 0;
}

static int workload_restart(int changed_pair, int exhaust) {
  probe_start();
  for (int attempt = 0; attempt < (exhaust ? 3 : 1); attempt++) {
    const int windows = changed_pair ? LA_WINDOWS : LA_AA;
    for (int i = 0; i < windows; i++) {
      int changed = changed_pair ? i == LA_ON1 : i == 0;
      probe_window(g.land_trial.mode ? 25 : 20, changed ? 250 : 100, 60);
    }
    if (attempt < 2) {
      CHECK(!lines && !g.land_trial.mode && g.land_trial.index == 0);
      CHECK(!g.land_trial.qualified && !g.land_trial.windows[0].frames && !g.land_trial.noise[LA_FPS]);
    }
  }
  if (exhaust)
    CHECK(lines == 1 && !g.land_trial.mode && !strcmp(g.land_trial.reason, changed_pair ? "changed_workload" : "AA_workload"));
  else {
    for (int i = 0; i < LA_WINDOWS; i++)
      probe_window(g.land_trial.mode ? 25 : 20, 100, 60);
    CHECK(lines == 1 && g.land_trial.mode && !strcmp(g.land_trial.reason, "paired_gain"));
  }
  return 0;
}

// Rounded window summaries from field captures. Order: FPS, tail FPS, then
// acquire and present mean/p95/p99 in ms. Equal work isolates the decision.
static struct la_window measured_window(const double sample[8]) {
  struct la_window w = {.frames = 100, .draws = 1070, .work = {.bytes = 1000, .staged = 1, .staged_bytes = 1000}};
  w.m[LA_FPS] = sample[0];
  w.m[LA_TAIL_FPS] = sample[1];
  memcpy(w.m + LA_ACQ, sample + 2, 6 * sizeof(double));
  return w;
}
static int field_pressure(void) {
  static const double fast[][8] = {
    {39.94,39.06, .10,.17,.24, 1.18,3.65,5.70}, {56.36,55.72, .12,.21,.28, .80,2.39,7.85},
    {40.09,39.52, .10,.18,.22, 1.13,4.68,6.13}, {56.10,55.54, .12,.21,.28, .64,1.64,3.68}
  };
  static const double slow[][8] = {
    {19.38,19.35, .12,.18,.26, 2.50,10.05,11.57}, {17.55,17.72, .21,.32,.65, 12.73,22.04,25.55},
    {19.16,19.63, .13,.17,.97, 2.33,9.32,27.15}, {17.49,17.30, .21,.29,.42, 12.68,19.77,24.56}
  };
  const double quiet[LA_METRICS] = {[LA_ACQ]=.01,.02,.03,.28,.71,1.82};
  const double noisy[LA_METRICS] = {[LA_ACQ]=.00,.03,.14,.36,1.35,5.09};
  unsigned fast_tails = 0, slow_tails = 0;
  for (int i = 0; i < 4; i += 2) {
    struct la_window off = measured_window(fast[i]), on = measured_window(fast[i+1]);
    CHECK(!la_compare(&off, &on, quiet, &fast_tails));
    off = measured_window(slow[i]);
    on = measured_window(slow[i+1]);
    const char *reason = la_compare(&off, &on, noisy, &slow_tails);
    CHECK(reason && !strcmp(reason, LA_REASON_OFF_FPS_WITHIN_NOISE));
    // Force a gain while retaining the measured WSI distribution on each pair.
    on.m[LA_FPS] = on.m[LA_TAIL_FPS] = 30;
    reason = la_compare(&off, &on, noisy, &slow_tails);
    CHECK(reason && !strcmp(reason, LA_REASON_OFF_PRESENT_PRESSURE));
  }
  for (int k = LA_ACQ; k < LA_METRICS; k++) {
    unsigned tails = 0;
    struct la_window off = measured_window(fast[0]), on = off;
    on.m[LA_FPS] = on.m[LA_TAIL_FPS] = 60;
    on.m[k] += 0.10;  // <1% of 16.67 ms.
    CHECK(!la_compare(&off, &on, quiet, &tails));
    on.m[k] = off.m[k] + 2.5;
    const char *reason = la_compare(&off, &on, quiet, &tails);
    if (k == LA_ACQ99 || k == LA_PRESENT99) {
      CHECK(!reason);  // One isolated sub-budget tail increase.
      reason = la_compare(&off, &on, quiet, &tails);
      CHECK(reason && !strcmp(reason, LA_REASON_OFF_PRESENT_PRESSURE));
      tails = 0;
      on.m[k] += 8;  // One tail now costs more than the entire measured saving.
      reason = la_compare(&off, &on, quiet, &tails);
    }
    CHECK(reason && !strcmp(reason, LA_REASON_OFF_PRESENT_PRESSURE));
  }
  struct la_window off = measured_window(fast[0]), on = off;
  unsigned tails = 0;
  on.m[LA_FPS] = on.m[LA_TAIL_FPS] = 60;
  on.m[LA_ACQ99] += 2.5;
  CHECK(!la_compare(&off, &on, quiet, &tails));
  on.m[LA_ACQ99] = off.m[LA_ACQ99];
  on.m[LA_PRESENT99] += 2.5;
  CHECK(!la_compare(&off, &on, quiet, &tails));  // Different WSI calls in each pair.
  tails = 0;
  off.m[LA_PRESENT99] = 15;
  on.m[LA_PRESENT99] = 17.5;  // Crosses one R1 frame even though the increase is smaller than the gain.
  const char *reason = la_compare(&off, &on, quiet, &tails);
  CHECK(reason && !strcmp(reason, LA_REASON_OFF_PRESENT_PRESSURE));
  return 0;
}
enum scenario {
  GAIN,
  LOSS,
  NOISE,
  NO_STAGE,
  PRESSURE,
  SECOND_LOSS,
  SECOND_EMPTY,
  HIGH_P99,
  WORKLOAD,
  SHORT_WINDOW,
  NO_GAIN,
  TAIL,
  STALE
};
static int run(enum scenario scenario, const char* reason) {
  struct la_trial t = {0};
  uint64_t now = LA_SECOND, draws = 0;
  // Cold start: sparse load presents for over a minute, then a full-rate black window.
  for (unsigned i = 0; i < 71; i++) {
    t.counts.bytes += 100;
    la_frame(&t, now += LA_SECOND, 1, 1, ++draws, 0);
  }
  CHECK(t.rejected > 0 && !t.qualified && !t.reason);
  la_frame(&t, now, 0, 0, draws, 1);
  for (unsigned i = 0; i < 301; i++)
    la_frame(&t, now += 20000000, 1, 1, draws, 0);
  CHECK(t.rejected > 0 && t.index == 0 && t.mode == 0 && !t.reason);
  la_frame(&t, now, 0, 0, draws, 1);  // Drain between the loading and field workload.
  const uint64_t gameplay = now;
  while (!t.reason && now - gameplay < (scenario == WORKLOAD ? 180 : 62) * LA_SECOND) {
    int on = t.mode;
    uint64_t dt = on ? 40000000 : 50000000, pressure = 1000000;
    if (scenario == NOISE)
      dt = on ? 46000000 : t.index < LA_AA && (t.index % 2) ? 45000000 : 50000000;
    if (scenario == LOSS || (scenario == SECOND_LOSS && t.index == LA_ON2))
      dt = on ? 60000000 : 50000000;
    if (scenario == NO_GAIN)
      dt = 50000000;
    if (scenario == SHORT_WINDOW)
      dt = 110000000;
    if (scenario == PRESSURE && on)
      pressure += 1000000;
    if (scenario == TAIL && on && t.start && now - t.start >= 4 * LA_SECOND)
      dt = 65000000;
    if (scenario == HIGH_P99 && on && t.n < 75 && t.n % 25 == 0)
      dt = 90000000;
    now += dt;
    draws += 100;
    t.counts.bytes += scenario == WORKLOAD && on ? 200 : 100;
    t.counts.spans++;
    t.counts.subs++;
    if (on && scenario != NO_STAGE && !(scenario == SECOND_EMPTY && t.index == LA_ON2)) {
      t.counts.staged++;
      t.counts.staged_bytes += 100;
    }
    la_frame(&t, now, pressure, pressure, draws, scenario == STALE && on);
  }
  if (!t.reason) la_end(&t);
  if (!t.reason || strcmp(t.reason, reason))
    fprintf(stderr, "case %d: expected %s got %s (index %d)\n", scenario, reason,
            t.reason ? t.reason : "none", t.index);
  CHECK(t.reason && !strcmp(t.reason, reason));
  CHECK(t.mode == (scenario == GAIN));
  if (scenario == GAIN) {
    CHECK(t.qualified == LA_WINDOWS);
    CHECK(t.windows[LA_BASE].frames == 100 && t.windows[LA_ON1].frames == 125);
    CHECK(t.windows[LA_BASE].m[LA_FPS] == 20 && t.windows[LA_ON1].m[LA_FPS] == 25);
    CHECK(t.windows[LA_WARM].work.staged && t.windows[LA_ON2].work.staged);
  }
  int locked = t.mode;
  la_frame(&t, now + 120 * LA_SECOND, 0, 0, draws, 0);
  CHECK(t.mode == locked);
  return 0;
}
// 实测窗口：后段收益落入噪声且尾延迟升高，决策应重新试测。
static int recorded_drift_retry(void) {
  static const struct la_window raw[LA_WINDOWS] = {
      {.frames = 150, .draws = 920.4,
       .m = {29.96, 28.14, 61.60, 61.18, 0.500, 0.000, 0.500, 0.000, 0.12, 0.19, 0.23, 0.82, 1.33, 13.49},
       .work = {6710550400ULL, 3650, 150, 0, 0, 0, 0}},
      {.frames = 130, .draws = 922.4,
       .m = {25.77, 25.67, 62.49, 57.42, 0.508, 0.008, 0.520, 0.000, 0.11, 0.16, 0.19, 4.88, 14.36, 16.82},
       .work = {5771073344ULL, 3139, 129, 0, 0, 0, 0}},
      {.frames = 128, .draws = 922.4,
       .m = {25.40, 25.02, 68.27, 59.08, 0.531, 0.000, 0.560, 0.000, 0.11, 0.18, 0.22, 5.05, 15.86, 17.79},
       .work = {5726334976ULL, 3114, 128, 0, 0, 0, 0}},
      {.frames = 127, .draws = 920.0,
       .m = {25.34, 26.06, 65.15, 64.58, 0.559, 0.008, 0.520, 0.000, 0.12, 0.21, 0.26, 5.36, 15.94, 17.19},
       .work = {5636862336ULL, 3066, 126, 0, 0, 0, 0}},
      {.frames = 120, .draws = 920.8,
       .m = {23.78, 23.17, 68.62, 63.21, 0.558, 0.000, 0.565, 0.000, 0.12, 0.18, 0.26, 6.14, 16.67, 18.21},
       .work = {5368440320ULL, 2920, 120, 0, 0, 0, 0}},
      {.frames = 120, .draws = 920.0,
       .m = {24.00, 24.40, 67.23, 67.09, 0.517, 0.008, 0.500, 0.000, 0.11, 0.18, 0.21, 5.81, 17.40, 18.44},
       .work = {5413178688ULL, 2945, 121, 0, 0, 0, 0}},
      {.frames = 123, .draws = 921.3,
       .m = {24.54, 25.38, 62.99, 62.13, 0.537, 0.008, 0.520, 0.000, 0.12, 0.19, 0.24, 6.13, 16.37, 18.11},
       .work = {5457915008ULL, 2969, 122, 0, 0, 0, 0}},
      {.frames = 159, .draws = 922.4,
       .m = {31.77, 32.61, 41.35, 37.93, 0.409, 0.006, 0.406, 0.000, 0.11, 0.16, 0.23, 5.32, 16.56, 18.38},
       .work = {7157919744ULL, 3893, 160, 3893, 7157919744ULL, 0, 0}},
      {.frames = 155, .draws = 921.7,
       .m = {30.86, 31.10, 43.20, 39.46, 0.484, 0.000, 0.548, 0.000, 0.11, 0.15, 0.25, 5.81, 16.41, 22.27},
       .work = {6889497728ULL, 3747, 154, 3747, 6889497728ULL, 0, 0}},
      {.frames = 164, .draws = 920.2,
       .m = {32.62, 37.50, 95.83, 35.73, 0.299, 0.006, 0.135, 0.000, 0.13, 0.34, 0.42, 4.12, 16.16, 25.97},
       .work = {7336867072ULL, 3990, 164, 3990, 7336867072ULL, 0, 0}},
      {.frames = 148, .draws = 920.2,
       .m = {29.35, 29.42, 67.78, 52.46, 0.507, 0.007, 0.517, 0.000, 0.11, 0.16, 0.29, 1.16, 4.76, 5.95},
       .work = {6621075712ULL, 3601, 148, 0, 0, 0, 0}},
  };
  struct la_trial t = {.index = LA_OFF2, .qualified = LA_OFF2, .restarts = 1};
  memcpy(t.windows, raw, sizeof raw);
  CHECK(!la_calibrate(&t));
  const double fps_noise = t.noise[LA_FPS];
  unsigned tails = 0;
  const char* late_pair = la_compare(&raw[LA_OFF2], &raw[LA_ON2], t.noise, &tails);
  CHECK(late_pair && !strcmp(late_pair, LA_REASON_OFF_FPS_WITHIN_NOISE));
  CHECK(raw[LA_ON2].m[LA_P99] - raw[LA_OFF2].m[LA_P99] > t.noise[LA_P99]);
  la_complete_window(&t);
  printf("recorded drift early/late %.2f/%.2f FPS: AA %.3f, late pair %s, mode=%d reason=%s retries=%u\n",
         raw[LA_ON1].m[LA_FPS], raw[LA_ON2].m[LA_FPS], fps_noise, late_pair,
         t.mode, t.reason ? t.reason : "retry", t.restarts);
  CHECK(!t.reason && !t.mode && t.restarts == LA_MAX_RESTARTS && t.index == 0 && t.epoch == 1);
  CHECK(!t.qualified && !t.windows[LA_OFF2].frames && !t.noise[LA_FPS]);

  // 同一批窗再现时不能反复回到试测。零收益与负收益直接锁 R0。
  const double factors[] = {1.0, 0.95};
  for (unsigned i = 0; i <= sizeof factors / sizeof *factors; i++) {
    const int exhausted = i == sizeof factors / sizeof *factors;
    t = (struct la_trial){.index = LA_OFF2, .qualified = LA_OFF2,
                         .restarts = exhausted ? LA_MAX_RESTARTS : 0};
    memcpy(t.windows, raw, sizeof raw);
    if (!exhausted) {
      t.windows[LA_ON1].m[LA_FPS] = raw[LA_BASE].m[LA_FPS] * factors[i];
      t.windows[LA_ON2].m[LA_FPS] = raw[LA_OFF2].m[LA_FPS] * factors[i];
    }
    CHECK(!la_calibrate(&t));
    la_complete_window(&t);
    CHECK(!t.mode && t.reason && !strcmp(t.reason, LA_REASON_OFF_R0_DRIFT));
    CHECK(t.restarts == (exhausted ? LA_MAX_RESTARTS : 0) && t.qualified == LA_WINDOWS);
    printf("drift control %s: mode=%d reason=%s retries=%u\n",
           exhausted ? "retry-exhausted" : i ? "negative-gain" : "zero-gain",
           t.mode, t.reason, t.restarts);
  }
  return 0;
}

// 实测窗口中，首对尾段 p99 取到了 41 帧中的唯一尖刺。
static const struct la_window recorded_tail[LA_WINDOWS] = {
      {.frames = 176, .draws = 917.4,
       .m = {35.18, 35.02, 47.46, 46.23, 0.415, 0.000, 0.471, 0.000, 0.15, 0.33, 0.38, 0.51, 0.88, 2.21},
       .work = {7077477440ULL, 4400, 176, 0, 0, 0, 0}},
      {.frames = 177, .draws = 920.5,
       .m = {35.26, 35.22, 45.20, 45.20, 0.362, 0.000, 0.400, 0.000, 0.16, 0.35, 0.43, 0.55, 0.88, 4.36},
       .work = {7117690380ULL, 4425, 177, 0, 0, 0, 0}},
      {.frames = 173, .draws = 919.9,
       .m = {34.60, 34.03, 51.12, 45.35, 0.416, 0.000, 0.441, 0.000, 0.17, 0.35, 0.40, 0.51, 0.92, 1.42},
       .work = {6956838620ULL, 4325, 173, 0, 0, 0, 0}},
      {.frames = 175, .draws = 921.1,
       .m = {34.86, 36.30, 46.10, 39.61, 0.343, 0.006, 0.333, 0.000, 0.16, 0.32, 0.38, 0.50, 0.85, 1.19},
       .work = {7037264500ULL, 4375, 175, 0, 0, 0, 0}},
      {.frames = 175, .draws = 920.2,
       .m = {34.86, 35.08, 44.03, 40.72, 0.377, 0.000, 0.382, 0.000, 0.16, 0.35, 0.41, 0.49, 0.87, 1.40},
       .work = {7037264500ULL, 4375, 175, 0, 0, 0, 0}},
      {.frames = 177, .draws = 920.4,
       .m = {35.28, 36.15, 44.55, 41.14, 0.328, 0.000, 0.278, 0.000, 0.16, 0.35, 0.40, 0.51, 0.79, 1.38},
       .work = {7077477440ULL, 4400, 176, 0, 0, 0, 0}},
      {.frames = 174, .draws = 921.3,
       .m = {34.63, 34.17, 50.52, 50.52, 0.374, 0.000, 0.412, 0.000, 0.16, 0.34, 0.39, 0.56, 0.90, 4.89},
       .work = {6997051560ULL, 4350, 174, 0, 0, 0, 0}},
      {.frames = 226, .draws = 922.3,
       .m = {45.14, 45.33, 32.17, 30.69, 0.009, 0.000, 0.000, 0.000, 0.12, 0.17, 0.24, 0.58, 0.54, 13.20},
       .work = {9088124440ULL, 5650, 226, 5650, 9088124440ULL, 0, 1}},
      {.frames = 226, .draws = 921.2, .tail_second_ms = 29.860,
       .m = {45.07, 42.04, 35.30, 94.70, 0.013, 0.000, 0.024, 0.000, 0.12, 0.16, 0.20, 0.50, 0.55, 0.81},
       .work = {9047911500ULL, 5625, 225, 5625, 9047911500ULL, 0, 0}},
      {.frames = 229, .draws = 922.6,
       .m = {45.78, 47.89, 27.72, 26.14, 0.009, 0.004, 0.000, 0.000, 0.12, 0.15, 0.17, 0.45, 0.57, 0.61},
       .work = {9208763260ULL, 5725, 229, 5725, 9208763260ULL, 0, 0}},
      {.frames = 171, .draws = 921.5,
       .m = {34.03, 34.10, 52.32, 47.02, 0.427, 0.000, 0.412, 0.000, 0.15, 0.32, 0.43, 0.45, 0.68, 0.94},
       .work = {6836199800ULL, 4250, 170, 0, 0, 0, 0}},
};
static void load_recorded_tail(struct la_trial* t, unsigned restarts) {
  *t = (struct la_trial){.index = LA_OFF2, .qualified = LA_OFF2, .restarts = restarts};
  memcpy(t->windows, recorded_tail, sizeof recorded_tail);
}
static int recorded_tail_retry(void) {
  struct la_trial t;
  load_recorded_tail(&t, LA_MAX_RESTARTS - 1);
  CHECK(!la_calibrate(&t));
  const double limit = t.windows[LA_BASE].m[LA_TAIL_P99] + t.noise[LA_TAIL_P99];
  CHECK(fabs(limit - 56.26) < 1e-10 && recorded_tail[LA_ON1].tail_second_ms < limit);
  la_complete_window(&t);
  if (t.reason)
    fprintf(stderr, "recorded tail: expected R0 resample, got mode=%d reason=%s\n", t.mode, t.reason);
  CHECK(!t.reason && !t.mode && t.restarts == LA_MAX_RESTARTS && t.epoch == 1);
  CHECK(!t.index && !t.qualified && !t.windows[LA_ON1].frames && !t.noise[LA_TAIL_P99]);
  return 0;
}
static int recorded_tail_controls(void) {
  static const struct {
    int window;
    enum la_metric metric;
    double value;
    const char* reason;
  } cases[] = {
      {LA_ON1, LA_P99, 70, LA_REASON_OFF_FRAME_TAIL},
      {LA_ON1, LA_LONG100, .02, LA_REASON_OFF_FRAME_TAIL},
      {LA_ON1, LA_PRESENT95, 2, LA_REASON_OFF_FRAME_TAIL},
      {LA_ON2, LA_P99, 70, LA_REASON_OFF_FRAME_TAIL},
      {LA_OFF2, LA_FPS, 48, LA_REASON_OFF_R0_DRIFT},
  };
  struct la_trial t;
  for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
    load_recorded_tail(&t, 0);
    t.windows[cases[i].window].m[cases[i].metric] = cases[i].value;
    CHECK(!la_calibrate(&t));
    la_complete_window(&t);
    CHECK(!t.mode && !t.restarts && t.reason && !strcmp(t.reason, cases[i].reason));
  }

  load_recorded_tail(&t, 0);
  t.index = LA_WARM;
  t.qualified = LA_WARM;
  t.windows[LA_WARM].work.staged = 0;
  la_complete_window(&t);
  CHECK(!t.mode && !t.restarts && t.reason && !strcmp(t.reason, LA_REASON_OFF_NO_COMPLETED_STAGING));

  // 即使 A/A 能容许长帧比例，超过 100 ms 的尾段帧也不能触发重采样。
  load_recorded_tail(&t, 0);
  t.windows[0].m[LA_TAIL100] = .05;
  t.windows[LA_ON1].m[LA_TAIL_P99] = 104;
  t.windows[LA_ON1].m[LA_TAIL100] = 1.0 / 41;
  t.windows[LA_ON1].m[LA_LONG100] = 1.0 / 226;
  CHECK(!la_calibrate(&t));
  la_complete_window(&t);
  CHECK(!t.mode && !t.restarts && t.reason && !strcmp(t.reason, LA_REASON_OFF_FRAME_TAIL));

  // 两对的 present p99 各自可过，重复恶化仍应触发既有 WSI 保护。
  load_recorded_tail(&t, 0);
  t.windows[LA_ON1].m[LA_PRESENT99] = t.windows[LA_BASE].m[LA_PRESENT99] + 5;
  t.windows[LA_ON2].m[LA_PRESENT99] = t.windows[LA_OFF2].m[LA_PRESENT99] + 3.5;
  CHECK(!la_calibrate(&t));
  la_complete_window(&t);
  CHECK(!t.mode && !t.restarts && t.reason && !strcmp(t.reason, LA_REASON_OFF_FRAME_TAIL));
  return 0;
}

int main(void) {
  CHECK(!recorded_tail_retry());
  CHECK(!sampled_single_tail(LA_ON1, 1));
  CHECK(!sampled_single_tail(LA_ON2, 1));
  CHECK(!sampled_single_tail(LA_ON1, 0));
  CHECK(!repeated_single_tail());
  CHECK(!sampled_tail_rejected());
  CHECK(!recorded_tail_controls());
  CHECK(!recorded_drift_retry());
  CHECK(fc_value("nvk_land_readback", "auto") == 2 && fc_value("nvk_land_readback", "1") == 1);
  CHECK(fc_value("nvk_land_readback", "0") == 0 && fc_value("nvk_land_readback", "2") == 0);
  CHECK(fc_value("unrelated", "auto") == 0 && fc_value("unrelated", "12") == 12);
  struct la_trial t = {0};
  la_frame(&t, 90000000000ull, 0, 0, 0, 0);
  CHECK(t.start == 90000000000ull && !t.mode && !t.reason);
  la_end(&t);
  CHECK(!t.mode && !strcmp(t.reason, "insufficient_samples") && t.qualified == 0);
  CHECK(!menu_then_play(60));
  CHECK(!menu_then_play(30));
  CHECK(!menu_then_play(120));
  CHECK(!cap_after_start());
  CHECK(!workload_restart(0, 0));
  CHECK(!workload_restart(1, 0));
  CHECK(!workload_restart(0, 1));
  CHECK(!workload_restart(1, 1));
  for (int i = NONE; i <= THERMAL; i++)
    CHECK(!direct_only((enum interrupt)i));
  CHECK(!session_logs(0));
  CHECK(!session_logs(LA_WINDOWS));
  CHECK(!session_logs(LA_WARM));
  CHECK(!field_pressure());
  CHECK(!run(GAIN, "paired_gain"));
  CHECK(!run(LOSS, "fps_within_noise"));
  CHECK(!run(NO_GAIN, "fps_within_noise"));
  CHECK(!run(NOISE, "fps_within_noise"));
  CHECK(!run(NO_STAGE, "no_completed_staging"));
  CHECK(!run(SECOND_EMPTY, "no_completed_staging"));
  CHECK(!run(HIGH_P99, "frame_tail"));
  CHECK(!run(PRESSURE, "present_pressure"));
  CHECK(!run(SECOND_LOSS, "fps_within_noise"));
  CHECK(!run(WORKLOAD, "changed_workload"));
  CHECK(!run(SHORT_WINDOW, "insufficient_samples"));
  CHECK(!run(TAIL, "tail_fps"));
  CHECK(!run(STALE, "insufficient_samples"));
  puts(
      "PASS land auto: capped menu to gameplay at 30/60/120 Hz, bounded workload restarts, stale epoch drain, cold start, both pairs, AA noise, frame coverage, actual staging, tail, WSI, "
      "single-tail resample and lock controls, loading, 11 consecutive direct-only windows, retained exit and insufficient samples");
  return 0;
}
