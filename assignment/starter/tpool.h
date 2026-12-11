/*
 * tpool.h - Shisa's Ramen Shop (SP 2026 HW4)
 *
 * You MAY define struct tpool, add your own types, and add more #include
 * lines (e.g. <pthread.h>). You MUST NOT change the signatures of the four
 * API functions below.
 *
 * Only pthread (pthread_mutex_t / pthread_cond_t) and the standard C library
 * are needed. Do not keep mutable pool state in global or static variables
 * (C6): every pool must own and manage its own state, and several pools may
 * be alive at the same time.
 */
#ifndef HW4_TPOOL_H
#define HW4_TPOOL_H

#include "kitchen.h"

/*
 * TODO: Define any helper types you need. A suggested design uses an
 * order queue (main thread -> frontend) and a job queue (frontend ->
 * workers); other organizations are allowed as long as every requirement
 * holds. With that design you might need, for example:
 *   - an entry of the order queue
 *   - a job of the job queue
 *   - per-order / per-bowl bookkeeping
 */

/*
 * The pool's state. Only the declaration is given here; define the full
 * struct tpool yourself, either in this file or in tpool.c. Typical members
 * include:
 *   - the frontend thread and the worker threads
 *   - mutex(es) and condition variable(s)
 *   - your queues (e.g. an order queue and a job queue)
 *   - whatever you use to track outstanding work, so tpool_synchronize()
 *     knows when every covered order has been served
 *   - a flag telling the threads to shut down
 */
struct tpool;

/* Create 1 frontend thread and num_threads worker threads (1..32). */
struct tpool *tpool_init(int num_threads);

/*
 * Submit an order without waiting for any cooking or for a free worker (R8).
 * Brief lock contention or memory allocation is fine.
 */
void tpool_order(struct tpool *pool, Order *order);

/* Block until every order accepted before this call is fully served. */
void tpool_synchronize(struct tpool *pool);

/*
 * Before returning, make sure every thread of the pool has terminated, its
 * thread resources have been reclaimed, and everything the pool allocated
 * has been released (R12).
 */
void tpool_destroy(struct tpool *pool);

#endif /* HW4_TPOOL_H */
