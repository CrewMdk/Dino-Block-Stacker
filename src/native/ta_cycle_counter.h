#pragma once
/* Portable entropy / cycle-ish counter.
 * __builtin_readcyclecounter() emits MRC p15 on ARMv7 and causes SIGILL
 * (ILL_ILLOPC) on many Android 32-bit devices where the PMU is not user-accessible.
 * On Android (and as a safe default) use CLOCK_MONOTONIC instead. */
#include <stdint.h>
#if defined(__ANDROID__) || defined(TA_ANDROID)
#include <time.h>
static inline uint64_t ta_cycle_counter(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 1;
  }
  return ((uint64_t)ts.tv_sec * 1000000000ull) ^ (uint64_t)ts.tv_nsec;
}
#else
static inline uint64_t ta_cycle_counter(void) {
  return __builtin_readcyclecounter();
}
#endif
