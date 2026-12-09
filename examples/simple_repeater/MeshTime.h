// MeshTime.h -- set a clockless node's time from the mesh after boot.
//
// Boards without a battery-backed clock or GPS start with a date in the past.
// Every advert carries its sender's timestamp and is signature-verified, so a
// few of them from different nodes that agree are a good clock. The clock only
// ever moves forward, and one node with a wrong clock cannot move it alone.

#ifndef _MESH_TIME_H
#define _MESH_TIME_H

#include <stdint.h>
#include <string.h>

#define MESHTIME_VOTES          5      // distinct nodes remembered
#define MESHTIME_QUORUM         3      // nodes that must agree
#define MESHTIME_AGREE_SECS     600    // "agree" = within 10 minutes of the median
#define MESHTIME_MIN_STEP_SECS  120    // do not bother with smaller corrections
#define MESHTIME_MIN_EPOCH      1735689600UL             // 2025-01-01: older stamps are unset clocks
#define MESHTIME_RECHECK_MS     (6UL * 60 * 60 * 1000)   // look again every 6 h (drift)

class MeshTime {
  struct Vote { uint8_t key[4]; uint32_t ts; uint32_t rx_ms; bool used; };
  Vote votes[MESHTIME_VOTES];
  uint8_t next;
  bool resting;            // a decision was made; wait before collecting again
  uint32_t rest_since_ms;
  uint32_t syncs;

public:
  MeshTime() { reset(); syncs = 0; }

  void reset() { memset(votes, 0, sizeof(votes)); next = 0; resting = false; rest_since_ms = 0; }
  uint32_t getSyncCount() const { return syncs; }

  // Feed one verified advert. Returns true when the clock should be set to
  // *new_time (always later than rtc_now).
  bool onAdvert(const uint8_t* pub_key, uint32_t ts, uint32_t now_ms, uint32_t rtc_now,
                uint32_t* new_time) {
    if (resting) {
      if ((uint32_t)(now_ms - rest_since_ms) < MESHTIME_RECHECK_MS) return false;
      reset();
    }
    if (ts < MESHTIME_MIN_EPOCH) return false;

    Vote* v = NULL;
    for (Vote& x : votes) {
      if (x.used && memcmp(x.key, pub_key, sizeof(x.key)) == 0) { v = &x; break; }
    }
    if (!v) { v = &votes[next]; next = (uint8_t)((next + 1) % MESHTIME_VOTES); }
    memcpy(v->key, pub_key, sizeof(v->key));
    v->ts = ts;
    v->rx_ms = now_ms;
    v->used = true;

    // project every vote to "now" and take the median
    uint32_t proj[MESHTIME_VOTES];
    int n = 0;
    for (const Vote& x : votes) {
      if (x.used) proj[n++] = x.ts + (uint32_t)(now_ms - x.rx_ms) / 1000u;
    }
    if (n < MESHTIME_QUORUM) return false;
    for (int a = 1; a < n; a++) {
      uint32_t e = proj[a]; int b = a - 1;
      while (b >= 0 && proj[b] > e) { proj[b + 1] = proj[b]; b--; }
      proj[b + 1] = e;
    }
    const uint32_t median = proj[n / 2];
    int agree = 0;
    for (int i = 0; i < n; i++) {
      uint32_t d = proj[i] > median ? proj[i] - median : median - proj[i];
      if (d <= MESHTIME_AGREE_SECS) agree++;
    }
    if (agree < MESHTIME_QUORUM) return false;

    resting = true;                    // decided either way; look again later
    rest_since_ms = now_ms;
    if (median <= rtc_now || median - rtc_now < MESHTIME_MIN_STEP_SECS) return false;
    *new_time = median;
    syncs++;
    return true;
  }
};

#endif // _MESH_TIME_H
