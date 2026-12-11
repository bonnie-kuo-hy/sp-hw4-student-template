#ifndef HW4_JUDGE_SCENARIO_H
#define HW4_JUDGE_SCENARIO_H

#include "evidence.h"

enum scenario_edge { ORDER_ENTER, ORDER_RETURN, SYNC_ENTER, SYNC_RETURN };

struct scenario_frames {
    struct event api, decision, opened, multi;
};

void scenario_configure(void);
void scenario_start(uint64_t pool, int workers);
void scenario_mark(struct scenario_frames *frames, enum scenario_edge edge,
                   uint64_t pool, uint64_t batch, uint64_t generation,
                   int order, int bowls, uint64_t unserved);
void scenario_send(const struct scenario_frames *frames);
void scenario_after_order(void);
void scenario_finish(void);

#endif
