/*
 * tpool.c - Shisa's Ramen Shop (SP 2026 HW4)
 *
 * Implement the thread pool described in the spec.
 * Read the Requirements (R1-R12) and Implementation Constraints (C1-C8)
 * carefully before you start.
 *
 * This starter only compiles: tpool_init() returns NULL and the other three
 * functions abort(). Replace every function body below.
 */
#include "tpool.h"

#include <stddef.h>
#include <stdlib.h>

/* Incomplete starter. Define struct tpool and implement all four APIs. */

/*
 * TODO: Frontend thread.
 * Splits each order into jobs (one soup job per order, one noodle job and
 * one topping job per bowl) and hands them to the workers. It never calls a
 * kitchen function. A suggested design: the frontend takes orders from an
 * order queue and pushes jobs into a job queue. Other organizations are
 * allowed as long as every requirement holds.
 */

/*
 * TODO: Worker threads.
 * Repeatedly take a job (e.g. from the job queue) and run it. The worker that
 * completes the last missing ingredient of a bowl makes sure the bowl gets
 * served. Idle threads must sleep on a condition variable (C4), and a
 * worker never blocks waiting for soup (C5).
 */

struct tpool *tpool_init(int num_threads)
{
    /*
     * TODO: Allocate and initialize the pool, then create exactly
     * 1 frontend thread and num_threads worker threads (C1).
     */
    (void)num_threads;
    return NULL;
}

void tpool_order(struct tpool *pool, Order *order)
{
    /*
     * TODO: Hand the order to the frontend (R8). Do not wait for any
     * cooking or for a free worker; brief lock contention or memory
     * allocation is fine.
     * The pool only borrows the order: never free or modify it (C8).
     */
    (void)pool;
    (void)order;
    abort();
}

void tpool_synchronize(struct tpool *pool)
{
    /*
     * TODO: Block until every order accepted by this pool before this call
     * has been fully served (R9, R10). After it returns, the pool must not
     * touch those orders again (R11).
     * Remember: empty queues do not mean every order has been served.
     */
    (void)pool;
    abort();
}

void tpool_destroy(struct tpool *pool)
{
    /*
     * TODO: Stop the pool. Before returning, make sure every thread of
     * this pool has terminated and its thread resources have been reclaimed
     * (joining is one common way), and that every resource the pool
     * allocated, including the pool itself, has been released (R12, C7).
     */
    (void)pool;
    abort();
}
