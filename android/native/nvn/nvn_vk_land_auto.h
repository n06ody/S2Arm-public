// Session-local readback experiment. All counters and sample times are monotonic.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
enum {
  LA_AA = 6,
  LA_BASE = 6,
  LA_WARM = 7,
  LA_ON1 = 8,
  LA_ON2 = 9,
  LA_OFF2 = 10,
  LA_WINDOWS = 11,
  LA_MAX_FRAMES = 2048,
  LA_MAX_RESTARTS = 2,
  LA_MIN_FRAMES = 50
};
// Active provider retirement bypasses backend close. Safe with a live renderer.
void nvn_vk_land_auto_report_exit(void);

// Decision log ABI, shared with the field-run parser.
#define LA_REASON_ON_PAIRED_GAIN "paired_gain"
#define LA_REASON_OFF_INSUFFICIENT_SAMPLES "insufficient_samples"
#define LA_REASON_OFF_NO_CACHED_TYPE "no_cached_type"
#define LA_REASON_OFF_COVERAGE "coverage"
#define LA_REASON_OFF_AA_WORKLOAD "AA_workload"
#define LA_REASON_OFF_NO_COMPLETED_STAGING "no_completed_staging"
#define LA_REASON_OFF_STAGING_GROWTH "staging_growth"
#define LA_REASON_OFF_CHANGED_WORKLOAD "changed_workload"
#define LA_REASON_OFF_R0_DRIFT "r0_drift"
#define LA_REASON_OFF_FPS_WITHIN_NOISE "fps_within_noise"
#define LA_REASON_OFF_TAIL_FPS "tail_fps"
#define LA_REASON_OFF_PRESENT_PRESSURE "present_pressure"
#define LA_REASON_OFF_FRAME_TAIL "frame_tail"
#define LA_SECOND UINT64_C(1000000000)
enum la_metric {
  LA_FPS,
  LA_TAIL_FPS,
  LA_P99,
  LA_TAIL_P99,
  LA_LONG33,
  LA_LONG100,
  LA_TAIL33,
  LA_TAIL100,
  LA_ACQ,
  LA_ACQ95,
  LA_ACQ99,
  LA_PRESENT,
  LA_PRESENT95,
  LA_PRESENT99,
  LA_METRICS
};
struct la_counts {
  uint64_t bytes, spans, subs, staged, staged_bytes, direct, allocs;
};
struct la_window {
  double m[LA_METRICS], draws, tail_second_ms;
  struct la_counts work;
  unsigned frames;
};
struct la_frame {
  uint64_t dt, acquire, present;
};
struct la_trial {
  struct la_window windows[LA_WINDOWS];
  double noise[LA_METRICS];
  struct la_frame frames[LA_MAX_FRAMES];
  struct la_counts counts, initial;
  uint64_t start, prev, draws, life, compile, decision_boottime_ns;
  int thermal, target, index, environment_set, mode, recovering, rejected, qualified, epoch;
  double period_s;  // Effective presentation period; zero means no known cap.
  unsigned n, empty_windows, capped_windows, restarts, tail_resampled;
  const char* reason;
};
static inline void la_lock(struct la_trial* t, int on, const char* reason) {
  if (t->reason)
    return;
  t->mode = on;
  t->reason = reason;
}
static inline void la_end(struct la_trial* t) {
  la_lock(t, 0, LA_REASON_OFF_INSUFFICIENT_SAMPLES);
}
// Drop both arms and their calibrated noise. Advancing epoch fences out completions
// from segments recorded before this restart, even if both sides selected R0.
static inline void la_reset_samples(struct la_trial* t) {
  t->start = t->prev = 0;
  t->n = t->empty_windows = 0;
  t->qualified = t->index = t->recovering = t->mode = 0;
  memset(t->windows, 0, sizeof t->windows);
  memset(t->noise, 0, sizeof t->noise);
  t->epoch++;
}
static inline void la_restart(struct la_trial* t, const char* reason) {
  if (t->restarts == LA_MAX_RESTARTS) {
    la_lock(t, 0, reason);
    return;
  }
  t->restarts++;
  t->rejected++;
  la_reset_samples(t);
}
// A sparse on-window cannot keep staging active indefinitely. Re-enter the same
// trial slot after a qualified off-window and a drain of prior in-flight work.
static inline void la_discard(struct la_trial* t) {
  t->n = 0;
  t->start = 0;
  t->empty_windows = 0;
  t->rejected++;
  if (t->mode) {
    t->mode = 0;
    t->recovering = 1;
    t->epoch++;
  }
}
static inline int la_on_window(int index) {
  return index >= LA_WARM && index <= LA_ON2;
}
static inline int la_cmp(const void* a, const void* b) {
  uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
  return (x > y) - (x < y);
}
static inline double la_quantile(const uint64_t* sorted, unsigned n, unsigned percent) {
  return sorted[(n * percent + 99) / 100 - 1] / 1e6;
}
static inline int la_close(double a, double b) {
  return a > 0 && b > 0 && fabs(a - b) <= .15 * fmin(a, b);
}
static inline int la_comparable(const struct la_window* a, const struct la_window* b) {
  return a->frames && b->frames && la_close(a->draws, b->draws) &&
         la_close((double)a->work.bytes / a->frames, (double)b->work.bytes / b->frames);
}
static inline const char* la_calibrate(struct la_trial* t) {
  for (int i = 0; i < LA_AA; i += 2) {
    const struct la_window *a = &t->windows[i], *b = a + 1;
    if (!la_comparable(a, b))
      return LA_REASON_OFF_AA_WORKLOAD;
    for (unsigned k = 0; k < LA_METRICS; k++) {
      double delta = fabs(a->m[k] - b->m[k]);
      if (k == LA_FPS)
        delta /= fmin(a->m[k], b->m[k]);
      // Nearest-rank p95 across three distinct R0/R0 pairs is the maximum.
      t->noise[k] = fmax(t->noise[k], delta);
    }
  }
  return NULL;
}
struct la_r0_band {
  double lo, hi;
};
static inline struct la_r0_band la_r0_band(const struct la_trial* t, const struct la_window* on) {
  struct la_r0_band band = {.lo = INFINITY};
  for (int i = 0; i < LA_WINDOWS; i++) {
    const struct la_window* off = &t->windows[i];
    if (la_on_window(i) || !la_comparable(off, on))
      continue;
    band.lo = fmin(band.lo, off->m[LA_FPS]);
    band.hi = fmax(band.hi, off->m[LA_FPS]);
  }
  return band;
}
static inline const char* la_validate_r0(const struct la_trial* t, const struct la_window* on) {
  const struct la_r0_band band = la_r0_band(t, on);
  if (!band.hi)
    return LA_REASON_OFF_CHANGED_WORKLOAD;
  const double gate = fmax(.05, t->noise[LA_FPS]);
  // R1 须超过最高可比 R0 加上跨窗漂移量。切回 R0 后的高窗仍参加计算，
  // 即使 A/A 很平稳也不能借最低 R0 锁定只有小幅增益的变化。
  const double drift = (band.hi - band.lo) / band.lo;
  if (on->m[LA_FPS] > band.hi * (1 + fmax(gate, drift)))
    return NULL;
  return drift > gate ? LA_REASON_OFF_R0_DRIFT : LA_REASON_OFF_FPS_WITHIN_NOISE;
}
static inline int la_r0_retry_pair(const struct la_trial* t, int off_index, int on_index) {
  const struct la_window* off = &t->windows[off_index];
  const struct la_window* on = &t->windows[on_index];
  if (!la_comparable(off, on) || !on->work.staged || !on->work.staged_bytes)
    return 0;
  const struct la_r0_band band = la_r0_band(t, on);
  // 两个 R1 都快于各自的所有可比 R0，且配对收益超过 5%，才值得重采。
  // 仍回到 R0，下一轮照常检查 A/A、完整漂移量和尾部保护。
  return on->m[LA_FPS] > fmax(band.hi, off->m[LA_FPS] * 1.05);
}
static inline const char* la_compare_pair(const struct la_window* off, const struct la_window* on,
                                          const double* noise, unsigned* prior_wsi_tails,
                                          int skip_tail_p99) {
  if (!on->work.staged || !on->work.staged_bytes)
    return LA_REASON_OFF_NO_COMPLETED_STAGING;
  if (!la_comparable(off, on))
    return LA_REASON_OFF_CHANGED_WORKLOAD;
  if (on->m[LA_FPS] <= off->m[LA_FPS] * (1 + fmax(.05, noise[LA_FPS])))
    return LA_REASON_OFF_FPS_WITHIN_NOISE;
  if (off->m[LA_TAIL_FPS] - on->m[LA_TAIL_FPS] > noise[LA_TAIL_FPS])
    return LA_REASON_OFF_TAIL_FPS;
  for (unsigned k = LA_P99; k <= LA_TAIL100; k++)
    if ((!skip_tail_p99 || k != LA_TAIL_P99) && on->m[k] - off->m[k] > noise[k])
      return LA_REASON_OFF_FRAME_TAIL;

  // Wall time in the WSI calls is part of a frame. Treat less than 1% of
  // the faster arm's frame interval as immaterial, even after a very quiet A/A.
  const double frame_ms = 1000.0 / on->m[LA_FPS];
  const double saved_ms = 1000.0 / off->m[LA_FPS] - frame_ms;
  for (unsigned k = LA_ACQ; k <= LA_PRESENT99; k++) {
    const double delta = on->m[k] - off->m[k];
    if (delta <= fmax(noise[k], .01 * frame_ms))
      continue;
    // Mean and p95 are sustained costs. A p99-only increase can veto on
    // one pair if it consumes the measured frame-time saving or a complete
    // frame budget. Smaller p99 increases must recur on the same WSI call.
    if (k != LA_ACQ99 && k != LA_PRESENT99)
      return LA_REASON_OFF_PRESENT_PRESSURE;
    const unsigned tail = 1u << (k - LA_ACQ);
    if (delta >= saved_ms || on->m[k] >= frame_ms || (*prior_wsi_tails & tail))
      return LA_REASON_OFF_PRESENT_PRESSURE;
    *prior_wsi_tails |= tail;
  }
  return NULL;
}
static inline const char* la_compare(const struct la_window* off, const struct la_window* on,
                                     const double* noise, unsigned* prior_wsi_tails) {
  return la_compare_pair(off, on, noise, prior_wsi_tails, 0);
}
static inline int la_isolated_tail(const struct la_window* off, const struct la_window* on, double noise) {
  return on->m[LA_TAIL_P99] - off->m[LA_TAIL_P99] > noise && !on->m[LA_TAIL100] &&
         on->tail_second_ms > 0 && on->tail_second_ms <= off->m[LA_TAIL_P99] + noise;
}
static inline int la_can_resample_tail(const struct la_trial* t) {
  const struct la_window *base = &t->windows[LA_BASE], *off2 = &t->windows[LA_OFF2];
  const struct la_window *on1 = &t->windows[LA_ON1], *on2 = &t->windows[LA_ON2];
  const int first = la_isolated_tail(base, on1, t->noise[LA_TAIL_P99]);
  const int second = la_isolated_tail(off2, on2, t->noise[LA_TAIL_P99]);
  if (first == second)
    return 0;
  unsigned wsi_tails = 0;
  return !la_compare_pair(base, on1, t->noise, &wsi_tails, first) &&
         !la_compare_pair(off2, on2, t->noise, &wsi_tails, second);
}
static inline void la_complete_window(struct la_trial* t) {
  const struct la_window* w = &t->windows[t->index];
  t->qualified++;
  const char* reason = NULL;
  if (t->index == LA_AA - 1)
    reason = la_calibrate(t);
  if (t->index == LA_WARM && !w->work.staged)
    reason = LA_REASON_OFF_NO_COMPLETED_STAGING;
  if ((t->index == LA_ON1 || t->index == LA_ON2) && w->work.allocs)
    reason = LA_REASON_OFF_STAGING_GROWTH;
  if (t->index == LA_OFF2) {
    for (unsigned i = 0; i < LA_AA; i++)
      if (!la_comparable(&t->windows[i], &t->windows[LA_BASE]))
        reason = LA_REASON_OFF_AA_WORKLOAD;
    if (!la_comparable(&t->windows[LA_BASE], w))
      reason = LA_REASON_OFF_CHANGED_WORKLOAD;
    unsigned wsi_tails = 0;
    if (!reason)
      reason = la_validate_r0(t, &t->windows[LA_ON1]);
    if (!reason)
      reason = la_validate_r0(t, &t->windows[LA_ON2]);
    if (!reason)
      reason = la_compare(&t->windows[LA_BASE], &t->windows[LA_ON1], t->noise, &wsi_tails);
    if (!reason)
      reason = la_compare(w, &t->windows[LA_ON2], t->noise, &wsi_tails);
    // 短尾窗的 p99 可能只代表一帧。若两对的其余判据均通过，回到 R0 确认一次。
    if (reason && !strcmp(reason, LA_REASON_OFF_FRAME_TAIL) &&
        !t->tail_resampled && t->restarts < LA_MAX_RESTARTS && la_can_resample_tail(t)) {
      t->tail_resampled = 1;
      la_restart(t, reason);
      return;
    }
    if (!reason) {
      // 最后一窗属于 R0。通过试测后锁定本会话的回写模式。
      la_lock(t, 1, LA_REASON_ON_PAIRED_GAIN);
      t->epoch++;
    }
  }
  if (reason) {
    if (!strcmp(reason, LA_REASON_OFF_AA_WORKLOAD) || !strcmp(reason, LA_REASON_OFF_CHANGED_WORKLOAD) ||
        (!strcmp(reason, LA_REASON_OFF_R0_DRIFT) && la_r0_retry_pair(t, LA_BASE, LA_ON1) &&
         la_r0_retry_pair(t, LA_OFF2, LA_ON2)))
      la_restart(t, reason);
    else
      la_lock(t, 0, reason);
  } else if (!t->reason) {
    t->index++;
    int mode = la_on_window(t->index);
    t->mode = mode;
    t->epoch++;
  }
}
static inline void la_finish_window(struct la_trial* t, uint64_t now, uint64_t draws) {
  struct la_window* w = &t->windows[t->index];
  unsigned n = t->n, tail = n;
  uint64_t elapsed = 0, tail_ns = 0, acq = 0, present = 0;
  uint64_t v[LA_MAX_FRAMES];
  for (unsigned i = 0; i < n; i++) {
    struct la_frame f = t->frames[i];
    // Last one second of complete intervals; a straddling interval is excluded.
    if (elapsed >= now - t->start - LA_SECOND && tail == n)
      tail = i;
    elapsed += f.dt;
    if (i >= tail) {
      tail_ns += f.dt;
      w->m[LA_TAIL33] += f.dt > 33000000;
      w->m[LA_TAIL100] += f.dt > 100000000;
    }
    w->m[LA_LONG33] += f.dt > 33000000;
    w->m[LA_LONG100] += f.dt > 100000000;
    acq += f.acquire;
    present += f.present;
    v[i] = f.dt;
  }
  if (tail == n || !tail_ns || draws < t->draws) {
    memset(w, 0, sizeof *w);
    la_discard(t);
    return;
  }
  qsort(v + tail, n - tail, sizeof *v, la_cmp);
  w->m[LA_TAIL_P99] = la_quantile(v + tail, n - tail, 99);
  if (n - tail > 1)
    w->tail_second_ms = v[n - 2] / 1e6;
  qsort(v, n, sizeof *v, la_cmp);
  w->m[LA_P99] = la_quantile(v, n, 99);
  for (unsigned i = 0; i < n; i++)
    v[i] = t->frames[i].acquire;
  qsort(v, n, sizeof *v, la_cmp);
  w->m[LA_ACQ95] = la_quantile(v, n, 95);
  w->m[LA_ACQ99] = la_quantile(v, n, 99);
  for (unsigned i = 0; i < n; i++)
    v[i] = t->frames[i].present;
  qsort(v, n, sizeof *v, la_cmp);
  w->m[LA_PRESENT95] = la_quantile(v, n, 95);
  w->m[LA_PRESENT99] = la_quantile(v, n, 99);
  w->m[LA_ACQ] = acq / (1e6 * n);
  w->m[LA_PRESENT] = present / (1e6 * n);
  w->m[LA_FPS] = n * 1e9 / elapsed;
  w->m[LA_TAIL_FPS] = (n - tail) * 1e9 / tail_ns;
  w->m[LA_LONG33] /= n;
  w->m[LA_LONG100] /= n;
  w->m[LA_TAIL33] /= n - tail;
  w->m[LA_TAIL100] /= n - tail;
  w->frames = n;
  w->draws = (double)(draws - t->draws) / n;
#define LA_DELTA(k) w->work.k = t->counts.k - t->initial.k
  LA_DELTA(bytes);
  LA_DELTA(spans);
  LA_DELTA(subs);
  LA_DELTA(staged);
  LA_DELTA(staged_bytes);
  LA_DELTA(direct);
  LA_DELTA(allocs);
#undef LA_DELTA
  la_complete_window(t);
}
static inline void la_frame(struct la_trial* t, uint64_t now, uint64_t acquire, uint64_t present,
                            uint64_t draws, int stale) {
  if (t->reason)
    return;
  if (t->prev && now > t->prev && now - t->prev >= 5 * LA_SECOND) {
    la_discard(t);
    t->prev = 0;
  }
  if (stale) {
    t->empty_windows = 0;
    t->start = 0;
    t->n = 0;
    return;
  }
  if (!t->start) {
    if (t->counts.bytes != t->initial.bytes)
      t->empty_windows = 0;
    t->start = t->prev = now;
    t->draws = draws;
    t->initial = t->counts;
    t->n = 0;
    return;
  }
  if (now <= t->prev || t->n >= LA_MAX_FRAMES) {
    la_lock(t, 0, LA_REASON_OFF_COVERAGE);
    return;
  }
  t->frames[t->n++] = (struct la_frame){now - t->prev, acquire, present};
  t->prev = now;
  if (now - t->start < 5 * LA_SECOND)
    return;
  int covered = t->n >= LA_MIN_FRAMES && draws > t->draws;
  if (!covered || t->counts.bytes <= t->initial.bytes) {
    // A cached, coherent mapping lands directly even during sustained gameplay.
    // Keep these windows out of the A/B samples but bound the time spent probing.
    unsigned empty = covered && t->counts.bytes == t->initial.bytes ? t->empty_windows + 1 : 0;
    la_discard(t);
    t->empty_windows = empty;
    if (empty >= LA_WINDOWS)
      la_lock(t, 0, LA_REASON_OFF_NO_COMPLETED_STAGING);
    return;
  }
  t->empty_windows = 0;
  // Only R0 must have room to demonstrate the required gain. A successful R1
  // may itself hit the cap. Check after the direct-only budget, before sorting.
  double gain = 1 + fmax(.05, t->noise[LA_FPS]);
  if (!t->mode && t->period_s > 0 && t->n * t->period_s * gain >= (now - t->start) / 1e9) {
    t->capped_windows++;
    if (t->index)
      la_restart(t, LA_REASON_OFF_CHANGED_WORKLOAD);
  } else if (t->recovering) {
    t->recovering = 0;
    t->mode = 1;
    t->epoch++;
  } else
    la_finish_window(t, now, draws);
  t->start = 0;
  t->n = 0;
}
