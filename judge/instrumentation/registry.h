#ifndef HW4_JUDGE_REGISTRY_H
#define HW4_JUDGE_REGISTRY_H

#include "kitchen.h"
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

struct tpool;
struct judge_pool;
struct judge_order;
struct hook_count;

enum hook_kind { NOODLE, SOUP, TOPPING, SERVE, HOOK_KINDS };

struct invocation {
    struct judge_order *order;
    struct hook_count *count;
    uint64_t id, pool, batch, generation, thread, gate_caller;
    uint64_t supplied[3];
    unsigned unverified_inputs;
    int soup_type;
    int order_id;
    int index;
    int bowl;
    enum hook_kind kind;
};

void judge_start(void);
void judge_finish(void);
_Noreturn void judge_driver_error(void);
struct judge_pool *judge_init_begin(int workers);
void judge_init_end(struct judge_pool *pool, struct tpool *handle);
struct judge_order *judge_order_begin(struct tpool *handle, Order *order);
void judge_order_end(struct judge_order *order);
struct judge_pool *judge_sync_begin(struct tpool *handle);
void judge_sync_end(struct judge_pool *pool);
void judge_retire(Order *order);
struct judge_pool *judge_destroy_begin(struct tpool *handle);
void judge_destroy_end(struct judge_pool *pool);
int judge_helper_create(pthread_t *thread, const pthread_attr_t *attrs,
                        void *(*start)(void *), void *arg);
bool judge_lifecycle_enabled(void);
uint64_t judge_pool_generation(struct tpool *handle);
void judge_multi_observe(uint64_t destroyed, uint64_t surviving);

struct judge_wait_caller {
    uint64_t thread, pool;
    bool student;
};

struct judge_idle_snapshot {
    uint64_t workers, members, revision;
    bool no_work, stable_membership;
};

struct judge_wait_caller judge_wait_caller(void);
struct judge_idle_snapshot judge_idle_snapshot(const uint64_t *pools, size_t count);

struct invocation judge_hook_enter(enum hook_kind kind, const Order *order,
                                   int bowl, const uint64_t supplied[3]);
void judge_hook_complete(struct invocation call, uint64_t value);

#endif
