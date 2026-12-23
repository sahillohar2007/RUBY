// Pure timing rules for proactive mode (no Arduino code, so they can be tested on a PC).
#pragma once

#define QUIET_START_MIN   (22 * 60 + 30)   // 22:30
#define DEFAULT_WAKE_MIN  (7 * 60)         // good morning + end of quiet hours, changeable by voice
#define NIGHT_MIN         (22 * 60 + 30)   // good night (the only thing allowed in quiet hours)
#define NUDGE_MIN         (21 * 60)        // daily smart nudge
#define WATER_FIRST_MIN   (10 * 60)
#define WATER_LAST_MIN    (20 * 60)
#define WATER_EVERY_MIN   120
#define GRACE_MIN         10               // later than this = skipped, not spoken

static inline bool isQuiet(int minuteOfDay, int wakeMin) {
  return minuteOfDay >= QUIET_START_MIN || minuteOfDay < wakeMin;
}
static inline bool isDueNow(int minuteOfDay, int target) {
  return minuteOfDay >= target && minuteOfDay < target + GRACE_MIN;
}
// Returns the water slot (minute of day) that is due now, or -1.
static inline int waterSlotDue(int minuteOfDay) {
  for (int m = WATER_FIRST_MIN; m <= WATER_LAST_MIN; m += WATER_EVERY_MIN)
    if (isDueNow(minuteOfDay, m)) return m;
  return -1;
}