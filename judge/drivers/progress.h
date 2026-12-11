#ifndef HW4_JUDGE_PROGRESS_H
#define HW4_JUDGE_PROGRESS_H

#include <stdbool.h>
#include "scenario.h"
#include "registry.h"

bool progress_configure(void);
bool progress_enabled(void);
void progress_start(uint64_t pool, int workers);
void progress_mark(struct event *frame, enum scenario_edge edge, uint64_t pool,
                   uint64_t batch, uint64_t generation, int order, int bowls);
void progress_complete(struct event *frame, struct invocation call);
void progress_after_order(void);
void progress_finish(void);

#endif
