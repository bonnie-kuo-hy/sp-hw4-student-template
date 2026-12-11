#include "multi_plan.h"
#include <string.h>

#define INIT(slot_, n_) {MULTI_INIT, slot_, {.workers = n_}}
#define ORDER(slot_, id_, soup_, bowls_) {MULTI_ORDER, slot_, {.order = {id_, soup_, bowls_}}}
#define SYNC(slot_) {.kind = MULTI_SYNC, .slot = slot_}
#define DESTROY(slot_) {.kind = MULTI_DESTROY_POOL, .slot = slot_}
#define OBSERVE(slot_, second_) {MULTI_OBSERVE, slot_, {.second = second_}}
#define IDLE {.kind = MULTI_IDLE, .slot = NO_POOL}
#define ARM(slot_, id_) {MULTI_ARM, slot_, {.target_id = id_}}
#define AWAIT(slot_, id_) {MULTI_AWAIT, slot_, {.target_id = id_}}
#define RELEASE(slot_, id_) {MULTI_RELEASE, slot_, {.target_id = id_}}

static const struct multi_action g4_01[] = {
    INIT(POOL_A, 4),
    OBSERVE(POOL_A, NO_POOL),
    ORDER(POOL_A, 90, 2, 4),
    SYNC(POOL_A),
    OBSERVE(POOL_A, NO_POOL),
    ORDER(POOL_A, 10, 2, 8),
    SYNC(POOL_A),
    DESTROY(POOL_A),
    OBSERVE(POOL_A, NO_POOL),
};

static const struct multi_action g4_02[] = {
    INIT(POOL_A, 2),
    IDLE,
    ORDER(POOL_A, 80, 1, 2),
    SYNC(POOL_A),
    IDLE,
    ORDER(POOL_A, 20, 1, 3),
    SYNC(POOL_A),
    DESTROY(POOL_A),
};

static const struct multi_action mp_01[] = {
    INIT(POOL_A, 2),
    INIT(POOL_B, 3),
    ORDER(POOL_A, 90, 7, 4),
    ORDER(POOL_B, 80, 7, 3),
    ORDER(POOL_A, 30, 2, 2),
    ORDER(POOL_B, 10, 3, 1),
    SYNC(POOL_A),
    ORDER(POOL_A, 20, 7, 3),
    SYNC(POOL_B),
    SYNC(POOL_A),
    DESTROY(POOL_A),
    ORDER(POOL_B, 5, 7, 5),
    SYNC(POOL_B),
    DESTROY(POOL_B),
};

static const struct multi_action mp_04[] = {
    INIT(POOL_A, 1),
    INIT(POOL_B, 1),
    ARM(POOL_A, 100),
    ORDER(POOL_A, 100, 2, 4),
    AWAIT(POOL_A, 100),
    ORDER(POOL_B, 20, 2, 3),
    SYNC(POOL_B),
    RELEASE(POOL_A, 100),
    SYNC(POOL_A),
    DESTROY(POOL_A),
    DESTROY(POOL_B),
};
#define PLAN(id_, control_, actions_) {id_, control_, actions_, sizeof(actions_) / sizeof(actions_[0])}

const struct multi_plan *judge_multi_plan(const char *id)
{
    static const struct multi_plan plans[] = {
        PLAN("G4-01", MULTI_NONE, g4_01),
        PLAN("G4-02", MULTI_NONE, g4_02),
        PLAN("MP-01", MULTI_NONE, mp_01),
        PLAN("MP-04", MULTI_PROGRESS, mp_04),
    };
    for (size_t i = 0; i < sizeof(plans) / sizeof(plans[0]); ++i)
        if (strcmp(plans[i].id, id) == 0)
            return &plans[i];
    return NULL;
}
