#ifndef HW4_JUDGE_MULTI_CONTROL_H
#define HW4_JUDGE_MULTI_CONTROL_H

#include "registry.h"
#include "evidence.h"

enum multi_kind { MULTI_NONE, MULTI_EMPTY_SYNC, MULTI_PROGRESS, MULTI_DESTROY, MULTI_LIFETIME };
enum multi_edge {
    MULTI_ORDER_ENTER, MULTI_ORDER_RETURN, MULTI_SYNC_ENTER, MULTI_SYNC_RETURN,
    MULTI_RETIRED, MULTI_DESTROY_ENTER, MULTI_DESTROY_RETURN
};

void multi_arm(enum multi_kind kind, uint64_t target_pool, int target_order, uint64_t observed_pool);
void multi_await(void);
void multi_release(void);
void multi_finish(void);
void multi_retired(uint64_t pool, uint64_t batch);

/* Registry acquires the observation lock in these functions. Callers send
   the prepared frames after releasing the Registry lock. */
void multi_api(struct event *frame, enum multi_edge edge, uint64_t pool, uint64_t batch,
               uint64_t generation, int order, int bowls, uint64_t unserved);
void multi_completion(struct event *frame, struct invocation call);
void multi_survival(struct event *frame, uint64_t pool, uint64_t survivor, bool r12, bool stable);

#endif
