#ifndef HW4_JUDGE_BOUNDARY_H
#define HW4_JUDGE_BOUNDARY_H

#include "tpool.h"

#ifdef HW4_INSTRUMENTED
#include "registry.h"
#else
#define judge_start() ((void)0)
#define judge_finish() ((void)0)
#define judge_driver_error() ((void)0)
#define judge_retire(order) ((void)(order))
#endif

static inline struct tpool *driver_init(int workers)
{
#ifdef HW4_INSTRUMENTED
    struct judge_pool *record = judge_init_begin(workers);
#endif
    struct tpool *pool = tpool_init(workers);
#ifdef HW4_INSTRUMENTED
    judge_init_end(record, pool);
#endif
    return pool;
}

static inline void driver_order(struct tpool *pool, Order *order)
{
#ifdef HW4_INSTRUMENTED
    struct judge_order *record = judge_order_begin(pool, order);
#endif
    tpool_order(pool, order);
#ifdef HW4_INSTRUMENTED
    judge_order_end(record);
#endif
}

static inline void driver_sync(struct tpool *pool)
{
#ifdef HW4_INSTRUMENTED
    struct judge_pool *record = judge_sync_begin(pool);
#endif
    tpool_synchronize(pool);
#ifdef HW4_INSTRUMENTED
    judge_sync_end(record);
#endif
}

static inline void driver_destroy(struct tpool *pool)
{
#ifdef HW4_INSTRUMENTED
    struct judge_pool *record = judge_destroy_begin(pool);
#endif
    tpool_destroy(pool);
#ifdef HW4_INSTRUMENTED
    judge_destroy_end(record);
#endif
}

#endif
