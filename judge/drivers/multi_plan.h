#ifndef HW4_JUDGE_MULTI_PLAN_H
#define HW4_JUDGE_MULTI_PLAN_H

#include "multi_control.h"
#include <stddef.h>

enum multi_slot { POOL_A, POOL_B, NO_POOL };
enum multi_action_kind {
    MULTI_INIT, MULTI_ORDER, MULTI_SYNC, MULTI_DESTROY_POOL, MULTI_OBSERVE,
    MULTI_IDLE, MULTI_ARM, MULTI_AWAIT, MULTI_RELEASE
};

struct multi_action {
    enum multi_action_kind kind;
    enum multi_slot slot;
    union {
        int workers;
        struct { int id, soup, bowls; } order;
        int target_id;
        enum multi_slot second;
    } value;
};

struct multi_plan {
    const char *id;
    enum multi_kind control;
    const struct multi_action *actions;
    size_t count;
};

const struct multi_plan *judge_multi_plan(const char *id);

#endif
