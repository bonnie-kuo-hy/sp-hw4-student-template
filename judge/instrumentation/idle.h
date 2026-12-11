#ifndef HW4_JUDGE_IDLE_H
#define HW4_JUDGE_IDLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { JUDGE_IDLE_SETTLE_MS = 100, JUDGE_IDLE_MEASURE_MS = 250 };

uint64_t judge_idle_measure(const char *scenario, const uint64_t *pools,
                            size_t count, bool after_sync);
void judge_idle_wakeup(uint64_t window, uint64_t pool, bool success);
void judge_idle_wait_summary(void);

#endif
