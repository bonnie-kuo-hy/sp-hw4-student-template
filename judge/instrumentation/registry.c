#define _GNU_SOURCE
#include "registry.h"
#include "compute.h"
#include "evidence.h"
#include "scenario.h"
#include "delay.h"
#include "progress.h"
#include "multi_control.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { RETIRED_CAP = 256, POOL_CAP = 4096, THREAD_CAP = 65536,
       THREAD_EVIDENCE_CAP = 4096, LIFETIME_FD_CAP = 128 };
enum order_state { SUBMITTING, ACCEPTED, SYNCHRONIZED, RETIRED };
enum pool_state { INITIALIZING, ACTIVE, DESTROYING, DESTROYED, INIT_FAILED };
enum api_phase { IDLE, INIT, ORDER, SYNC, DESTROY };
enum origin { MAIN, STUDENT, HELPER, UNKNOWN };
static const char *const phase_names[] = {"idle", "init", "order", "sync", "destroy"};
static const char *const origin_names[] = {"main", "student", "helper", "unknown"};
static const char *const pool_states[] = {"initializing", "active", "destroying", "destroyed", "init_failed"};
static const char *const hook_names[] = {"noodle", "soup", "topping", "serve"};

struct hook_count {
    uint64_t entered, completed, value;
};

struct bowl {
    struct hook_count noodle, topping, serve;
};

struct judge_order {
    struct judge_order *hash_next, *batch_next, *batch_prev;
    struct judge_pool *pool;
    Order *original;
    Order snapshot;
    uint64_t generation, batch;
    enum order_state state;
    struct hook_count soup;
    struct bowl bowls[];
};

struct judge_pool {
    struct judge_pool *next;
    struct judge_order *orders;
    struct tpool *handle;
    uint64_t id, batch, unserved, in_flight;
    uint64_t created, started, exited, failed, creating;
    uint64_t init_created, member_callers;
    uint64_t membership_revision, survivor, survivor_revision;
    struct thread_record *threads;
    uint64_t *callers;
    size_t caller_count, caller_capacity;
    int workers;
    bool synced;
    bool creation_uncertain;
    bool timely_reclamation;
    unsigned lifecycle_issues;
    enum pool_state state;
    enum api_phase phase;
};

struct thread_record {
    struct thread_record *next, *pool_next, *joined_by;
    struct judge_pool *pool;
    void *(*start)(void *);
    void *arg;
    uint64_t id, creator;
    pthread_t handle;
    int pidfd;
    enum origin origin;
    enum api_phase create_phase;
    bool create_done, create_ok, started, exited, started_in_init;
    bool early_exit_path;
    bool detached, detach_known, handle_valid, reclaiming, reclamation_uncertain;
    bool joined, terminated, in_time, cooked;
};

struct retired_order {
    uintptr_t address;
    uint64_t pool, generation, batch;
    int order_id;
};

static pthread_mutex_t registry = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local struct thread_record *identity;
static _Thread_local struct judge_pool *api_pool;
static struct thread_record main_record = {.id = 1, .origin = MAIN};
static struct judge_pool *pools;
static struct judge_order **active;
static size_t active_count, active_capacity;
static struct retired_order history[RETIRED_CAP];
static uint64_t pool_ids, generation, retired_count, thread_ids = 1;
static uint64_t hooks, unknown_caller, role_gap, c3_fail, c8_fail;
static uint64_t batches, verified_orders, verified_bowls, address_reuses;
static size_t peak_active;
static struct retired_order retired_identity(const Order *original);
static bool helper_mistake, finalizing;
static bool lifecycle;
static struct thread_record *threads;
static uint64_t membership_revision, lifecycle_events, lifecycle_dropped;
static unsigned lifetime_fds;

enum lifecycle_issue {
    CREATE_COUNT, LATE_CREATE, PREMATURE_TERMINATION, MEMBER_CARDINALITY,
    POST_DESTROY_LIVE, TERMINATED_UNRECLAIMED
};

enum termination_sample { BEFORE_DESTROY, INSIDE_DESTROY, AFTER_DESTROY };
enum task_sample { TASK_UNKNOWN, TASK_LIVE, TASK_TERMINATED };

struct lifecycle_frames {
    struct event records[40];
    size_t count;
};

static void lifecycle_pool_edge(struct event *, const struct judge_pool *, const char *, const char *);
static void lifecycle_observe(struct judge_pool *, enum termination_sample, struct lifecycle_frames *);
static void lifecycle_destroy_summary(struct event *, struct judge_pool *, struct lifecycle_frames *);
static void lifecycle_send(const struct lifecycle_frames *);
static bool pool_membership_known(const struct judge_pool *);
static enum task_sample observe_task(const struct thread_record *);

/* Older narrow diagnostics link only the Registry and never request TL-6. */
void judge_idle_wait_summary(void) __attribute__((weak));
void multi_api(struct event *, enum multi_edge, uint64_t, uint64_t, uint64_t, int, int,
               uint64_t) __attribute__((weak));
void multi_completion(struct event *, struct invocation) __attribute__((weak));
void multi_survival(struct event *, uint64_t, uint64_t, bool, bool) __attribute__((weak));

static void lock(void)
{
    if (pthread_mutex_lock(&registry) != 0)
        evidence_failure();
}

static void unlock(void)
{
    if (pthread_mutex_unlock(&registry) != 0)
        evidence_failure();
}

static _Noreturn void stop_with_scenario_locked(const char *cause, const char *reason,
                                              const char *check, uint64_t pool, uint64_t order,
                                              const struct scenario_frames *scenario)
{
    struct event frame;
    evidence_prepare(&frame, false, "abort",
                     ",\"cause\":\"%s\",\"reason\":\"%s\",\"check\":\"%s\","
                     "\"pool\":%" PRIu64 ",\"generation\":%" PRIu64,
                     cause, reason, check, pool, order);
    unlock();
    if (scenario)
        scenario_send(scenario);
    evidence_send(&frame);
    _Exit(strcmp(cause, "infra") == 0 ? 121 : 120);
}

static _Noreturn void stop_locked(const char *cause, const char *reason,
                                 const char *check, uint64_t pool, uint64_t order)
{
    stop_with_scenario_locked(cause, reason, check, pool, order, NULL);
}

static uint64_t next(uint64_t *count)
{
    if (*count == UINT64_MAX)
        stop_locked("infra", "counter_capacity", "", 0, 0);
    return ++*count;
}

static void api_trace(struct event *event, const struct judge_pool *pool, const char *edge)
{
    evidence_prepare(event, true, "api",
                     ",\"pool\":%" PRIu64 ",\"batch\":%" PRIu64
                     ",\"phase\":\"%s\",\"edge\":\"%s\"",
                     pool->id, pool->batch, phase_names[pool->phase], edge);
}

static void order_trace(struct event *frame, const struct judge_order *order, const char *state)
{
    evidence_prepare(frame, true, "order_lifecycle",
                     ",\"pool\":%" PRIu64 ",\"batch\":%" PRIu64
                     ",\"order\":%d,\"generation\":%" PRIu64 ",\"state\":\"%s\"",
                     order->pool->id, order->batch, order->snapshot.order_id,
                     order->generation, state);
}

static void require_main(void)
{
    if (identity != &main_record)
        stop_locked("infra", "driver_api_context", "", 0, 0);
}

static struct judge_pool *find_pool(struct tpool *handle)
{
    for (struct judge_pool *p = pools; p; p = p->next) {
        if (p->state == ACTIVE && p->handle == handle)
            return p;
    }
    stop_locked("infra", "unknown_pool_handle", "", 0, 0);
}

uint64_t judge_pool_generation(struct tpool *handle)
{
    lock();
    require_main();
    uint64_t id = find_pool(handle)->id;
    unlock();
    return id;
}

void judge_multi_observe(uint64_t destroyed, uint64_t surviving)
{
    struct event frame = {0};
    lock();
    require_main();
    const struct judge_pool *old = NULL, *live = NULL;
    for (const struct judge_pool *p = pools; p; p = p->next) {
        if (p->id == destroyed)
            old = p;
        if (p->id == surviving)
            live = p;
    }
    if (!old || old->state != DESTROYED || !live || live->state != ACTIVE || !multi_survival)
        stop_locked("infra", "multi_pool_observation", "", destroyed, 0);
    bool stable = old->survivor == surviving && old->survivor_revision == live->membership_revision &&
                  pool_membership_known(live) && live->started == live->created && !live->exited;
    multi_survival(&frame, destroyed, surviving, old->timely_reclamation, stable);
    unlock();
    evidence_send(&frame);
}

static void api_begin(struct judge_pool *pool, enum api_phase phase, struct event *frame)
{
    require_main();
    if (api_pool)
        stop_locked("infra", "nested_driver_api", "", pool->id, 0);
    api_pool = pool;
    pool->phase = phase;
    api_trace(frame, pool, "begin");
}

static void api_end(struct judge_pool *pool, enum api_phase phase, struct event *frame)
{
    require_main();
    if (api_pool != pool || pool->phase != phase)
        stop_locked("infra", "unpaired_driver_api", "", pool->id, 0);
    api_trace(frame, pool, "end");
    api_pool = NULL;
    pool->phase = IDLE;
}

void judge_start(void)
{
    evidence_open();
    scenario_configure();
    identity = &main_record;
    struct event frame;
    evidence_prepare(&frame, false, "run_start", ",\"trace_cap\":4096");
    evidence_send(&frame);
    delay_configure();
    const char *capability = getenv("HW4_LIFECYCLE");
    lifecycle = capability && strcmp(capability, "1") == 0;
    if (lifecycle) {
        evidence_prepare(&frame, false, "lifecycle_config", ",\"lifecycle_version\":1");
        evidence_send(&frame);
    }
}

bool judge_lifecycle_enabled(void)
{
    return lifecycle;
}

struct judge_wait_caller judge_wait_caller(void)
{
    if (!identity)
        return (struct judge_wait_caller){0};
    struct judge_pool *pool = identity == &main_record ? api_pool : identity->pool;
    return (struct judge_wait_caller){
        identity->id, pool ? pool->id : 0,
        identity->origin == STUDENT || (identity == &main_record && pool != NULL)
    };
}

struct judge_idle_snapshot judge_idle_snapshot(const uint64_t *ids, size_t count)
{
    struct judge_idle_snapshot state = {.no_work = count != 0, .stable_membership = count != 0};
    lock();
    require_main();
    size_t active_pools = 0, matching = 0;
    for (const struct judge_pool *p = pools; p; p = p->next) {
        if (p->state != ACTIVE)
            continue;
        ++active_pools;
        size_t i = 0;
        while (i < count && ids[i] != p->id)
            ++i;
        if (i == count)
            continue;
        ++matching;
        state.workers += p->workers;
        state.members += p->started - p->exited;
        state.no_work &= !p->orders && !p->unserved && !p->in_flight && p->phase == IDLE;
        state.stable_membership &= pool_membership_known(p) && p->started == p->created && !p->exited;
    }
    state.no_work &= active_pools == count && matching == count && !api_pool;
    state.stable_membership &= matching == count;
    state.revision = membership_revision;
    unlock();
    return state;
}

_Noreturn void judge_driver_error(void)
{
    lock();
    stop_locked("infra", "driver_error", "", 0, 0);
}

struct judge_pool *judge_init_begin(int workers)
{
    struct event frame, lifecycle_frame;
    struct judge_pool *pool = calloc(1, sizeof(*pool));
    lock();
    if (!pool || pool_ids == POOL_CAP)
        stop_locked("infra", "pool_capacity", "", 0, 0);
    pool->id = next(&pool_ids);
    pool->batch = 1;
    pool->workers = workers;
    pool->state = INITIALIZING;
    pool->next = pools;
    pools = pool;
    api_begin(pool, INIT, &frame);
    lifecycle_pool_edge(&lifecycle_frame, pool, "init", "begin");
    unlock();
    evidence_send(&frame);
    evidence_send(&lifecycle_frame);
    return pool;
}

void judge_init_end(struct judge_pool *pool, struct tpool *handle)
{
    struct event frame, lifecycle_frame;
    lock();
    if (!handle) {
        pool->state = INIT_FAILED;
        lifecycle_pool_edge(&lifecycle_frame, pool, "init", "end");
        unlock();
        evidence_send(&lifecycle_frame);
        lock();
        stop_locked("student", "init_failed", "", pool->id, 0);
    }
    for (struct judge_pool *p = pools; p; p = p->next) {
        if (p->state == ACTIVE && p->handle == handle)
            stop_locked("student", "ambiguous_pool_handle", "C6", pool->id, 0);
    }
    api_end(pool, INIT, &frame);
    pool->handle = handle;
    pool->state = ACTIVE;
    lifecycle_pool_edge(&lifecycle_frame, pool, "init", "end");
    unlock();
    evidence_send(&frame);
    evidence_send(&lifecycle_frame);
    scenario_start(pool->id, pool->workers);
}

static size_t address_slot(uintptr_t address, size_t capacity)
{
    uint64_t key = address;
    key ^= key >> 33;
    key *= UINT64_C(0xff51afd7ed558ccd);
    return (size_t)(key ^ (key >> 33)) & (capacity - 1);
}

static struct judge_order *find_order(const Order *order)
{
    if (active_capacity) {
        size_t slot = address_slot((uintptr_t)order, active_capacity);
        for (struct judge_order *o = active[slot]; o; o = o->hash_next) {
            if (o->original == order)
                return o;
        }
    }
    return NULL;
}

static void insert_order(struct judge_order *order)
{
    if (active_count == active_capacity / 2) {
        if (active_capacity > SIZE_MAX / sizeof(*active) / 2)
            stop_locked("infra", "order_table_capacity", "", 0, 0);
        size_t capacity = active_capacity ? active_capacity * 2 : 32;
        struct judge_order **table = calloc(capacity, sizeof(*table));
        if (!table)
            stop_locked("infra", "order_table_allocation", "", 0, 0);
        for (size_t i = 0; i < active_capacity; ++i) {
            struct judge_order *old = active[i];
            while (old) {
                struct judge_order *after = old->hash_next;
                size_t slot = address_slot((uintptr_t)old->original, capacity);
                old->hash_next = table[slot];
                table[slot] = old;
                old = after;
            }
        }
        free(active);
        active = table;
        active_capacity = capacity;
    }
    size_t slot = address_slot((uintptr_t)order->original, active_capacity);
    order->hash_next = active[slot];
    active[slot] = order;
    ++active_count;
    if (active_count > peak_active)
        peak_active = active_count;
}

static bool metadata_valid(const struct judge_order *order)
{
    const Order *live = order->original;
    return live->order_id == order->snapshot.order_id &&
           live->soup_type == order->snapshot.soup_type &&
           live->num_bowls == order->snapshot.num_bowls &&
           live->result == order->snapshot.result;
}

struct judge_order *judge_order_begin(struct tpool *handle, Order *order)
{
    struct event frame, lifecycle;
    lock();
    require_main();
    struct judge_pool *pool = find_pool(handle);
    if ((pool->synced && pool->orders) || !order || find_order(order) || order->order_id < 0 || order->soup_type < 0 ||
        order->num_bowls < 1 || order->num_bowls > 1000 || !order->result)
        stop_locked("infra", "invalid_driver_order", "", pool->id, 0);
    size_t length = (size_t)order->num_bowls;
    if (length > (SIZE_MAX - sizeof(struct judge_order)) / sizeof(struct bowl))
        stop_locked("infra", "order_record_capacity", "", pool->id, 0);
    struct judge_order *record = calloc(1, sizeof(*record) + length * sizeof(struct bowl));
    if (!record)
        stop_locked("infra", "order_record_allocation", "", pool->id, 0);
    record->original = order;
    record->snapshot = *order;
    record->pool = pool;
    record->generation = next(&generation);
    record->batch = pool->batch;
    record->state = SUBMITTING;
    if (retired_count && retired_identity(order).generation)
        next(&address_reuses);
    insert_order(record);
    record->batch_next = pool->orders;
    if (pool->orders)
        pool->orders->batch_prev = record;
    pool->orders = record;
    if (pool->unserved > UINT64_MAX - length)
        stop_locked("infra", "bowl_count_capacity", "", pool->id, record->generation);
    pool->unserved += length;
    pool->synced = false;
    api_begin(pool, ORDER, &frame);
    order_trace(&lifecycle, record, "submitting");
    struct scenario_frames observation = {0};
    scenario_mark(&observation, ORDER_ENTER, pool->id, pool->batch, record->generation,
                  record->snapshot.order_id, record->snapshot.num_bowls, pool->unserved);
    if (multi_api)
        multi_api(&observation.multi, MULTI_ORDER_ENTER, pool->id, pool->batch, record->generation,
                  record->snapshot.order_id, record->snapshot.num_bowls, pool->unserved);
    unlock();
    scenario_send(&observation);
    evidence_send(&frame);
    evidence_send(&lifecycle);
    return record;
}

void judge_order_end(struct judge_order *order)
{
    struct event frame, lifecycle;
    lock();
    struct scenario_frames observation = {0};
    scenario_mark(&observation, ORDER_RETURN, order->pool->id, order->batch,
                  order->generation, order->snapshot.order_id, order->snapshot.num_bowls, order->pool->unserved);
    order->state = ACCEPTED;
    if (multi_api)
        multi_api(&observation.multi, MULTI_ORDER_RETURN, order->pool->id, order->batch,
                  order->generation, order->snapshot.order_id, order->snapshot.num_bowls, order->pool->unserved);
    api_end(order->pool, ORDER, &frame);
    order_trace(&lifecycle, order, "accepted");
    unlock();
    scenario_send(&observation);
    evidence_send(&frame);
    evidence_send(&lifecycle);
    scenario_after_order();
}

struct judge_pool *judge_sync_begin(struct tpool *handle)
{
    struct event frame;
    lock();
    struct judge_pool *pool = find_pool(handle);
    /* Main is the only submitter, so the batch list is the captured set. */
    api_begin(pool, SYNC, &frame);
    struct scenario_frames observation = {0};
    scenario_mark(&observation, SYNC_ENTER, pool->id, pool->batch, 0, -1, 0, pool->unserved);
    if (multi_api)
        multi_api(&observation.multi, MULTI_SYNC_ENTER, pool->id, pool->batch, 0, -1, 0, pool->unserved);
    unlock();
    scenario_send(&observation);
    evidence_send(&frame);
    return pool;
}

static void order_issue(const struct judge_order *order, const char *check, const char *reason,
                        int bowl)
{
    struct event frame;
    evidence_prepare(&frame, false, "order_issue",
                     ",\"check\":\"%s\",\"reason\":\"%s\",\"pool\":%" PRIu64
                     ",\"generation\":%" PRIu64 ",\"batch\":%" PRIu64
                     ",\"order\":%d,\"bowl\":%d",
                     check, reason, order->pool->id, order->generation, order->batch,
                     order->snapshot.order_id, bowl);
    evidence_send(&frame);
}

static uint64_t canonical(const struct hook_count *count, enum ingredient_domain domain,
                          int order_id, int index)
{
    if (count->completed)
        return count->value;
    return compute_ingredient(ingredient_seed(domain, (uint32_t)order_id, (uint32_t)index));
}

struct batch_summary {
    uint64_t orders, bowls, hooks, missing, duplicates;
};

static void summarize_hook(struct batch_summary *summary, const struct hook_count *count)
{
    /* The sum is bounded by the checked process-wide entry count. */
    summary->hooks += count->entered;
    summary->missing += count->entered == 0;
    summary->duplicates += count->entered > 1 ? count->entered - 1 : 0;
}

static void check_outputs(const struct judge_order *order, struct batch_summary *summary)
{
    const Order *o = &order->snapshot;
    ++summary->orders;
    summary->bowls += (uint64_t)o->num_bowls;
    summarize_hook(summary, &order->soup);
    if (!order->soup.entered)
        order_issue(order, "R1", "missing_soup", -1);
    uint64_t soup = canonical(&order->soup, SOUP_DOMAIN, o->order_id, o->soup_type);
    for (int i = 0; i < o->num_bowls; ++i) {
        const struct bowl *b = &order->bowls[i];
        summarize_hook(summary, &b->noodle);
        summarize_hook(summary, &b->topping);
        summarize_hook(summary, &b->serve);
        if (!b->noodle.entered)
            order_issue(order, "R2", "missing_noodle", i);
        if (!b->topping.entered)
            order_issue(order, "R2", "missing_topping", i);
        uint64_t noodle = canonical(&b->noodle, NOODLE_DOMAIN, o->order_id, i);
        uint64_t topping = canonical(&b->topping, TOPPING_DOMAIN, o->order_id, i);
        uint64_t actual = o->result[i];
        if (actual != b->serve.value)
            order_issue(order, "C8", "result_changed_after_serve_store", i);
        if (actual != compute_result(noodle, soup, topping))
            order_issue(order, "WRONG_RESULT", "noncanonical_result", i);
    }
}

void judge_sync_end(struct judge_pool *pool)
{
    struct event frame;
    lock();
    struct scenario_frames observation = {0};
    scenario_mark(&observation, SYNC_RETURN, pool->id, pool->batch, 0, -1, 0, pool->unserved);
    if (multi_api)
        multi_api(&observation.multi, MULTI_SYNC_RETURN, pool->id, pool->batch, 0, -1, 0,
                  pool->unserved + (pool->unserved == 0 && pool->in_flight != 0));
    if (pool->unserved)
        stop_with_scenario_locked("student", "unserved_at_sync", HW4_CHECK_SYNC_SAFETY,
                                  pool->id, 0, &observation);
    if (pool->in_flight)
        stop_with_scenario_locked("uncertain", "inflight_after_completed_serves", "",
                                  pool->id, 0, &observation);
    api_end(pool, SYNC, &frame);
    /* Reject any subsequent hook for this batch before reading any results. */
    pool->synced = true;
    unlock();
    scenario_send(&observation);
    evidence_send(&frame);

    for (struct judge_order *o = pool->orders; o; o = o->batch_next) {
        lock();
        if (o->state != ACCEPTED)
            stop_locked("infra", "invalid_batch_state", "", pool->id, o->generation);
        if (!metadata_valid(o))
            stop_locked("student", "sync_metadata", "C8", pool->id, o->generation);
        o->state = SYNCHRONIZED;
        order_trace(&frame, o, "synchronized");
        unlock();
        evidence_send(&frame);
    }

    struct batch_summary summary = {0};
    for (struct judge_order *o = pool->orders; o; o = o->batch_next)
        check_outputs(o, &summary);

    lock();
    next(&batches);
    if (verified_orders > UINT64_MAX - summary.orders ||
        verified_bowls > UINT64_MAX - summary.bowls)
        stop_locked("infra", "summary_capacity", "", pool->id, 0);
    verified_orders += summary.orders;
    verified_bowls += summary.bowls;
    evidence_prepare(&frame, false, "batch",
                     ",\"pool\":%" PRIu64 ",\"batch\":%" PRIu64
                     ",\"orders\":%" PRIu64 ",\"bowls\":%" PRIu64 ",\"hooks\":%" PRIu64
                     ",\"missing\":%" PRIu64 ",\"duplicates\":%" PRIu64,
                     pool->id, pool->batch, summary.orders, summary.bowls, summary.hooks,
                     summary.missing, summary.duplicates);
    next(&pool->batch);
    unlock();
    evidence_send(&frame);
}

void judge_retire(Order *original)
{
    struct event frame;
    lock();
    require_main();
    struct judge_order *order = find_order(original);
    if (!order || order->state != SYNCHRONIZED)
        stop_locked("infra", "invalid_retirement", "", 0, 0);
    size_t slot = address_slot((uintptr_t)original, active_capacity);
    struct judge_order **hash = &active[slot];
    while (*hash != order)
        hash = &(*hash)->hash_next;
    *hash = order->hash_next;

    struct judge_pool *pool = order->pool;
    /* The Driver may print/sort in a different order than registration. */
    if (order->batch_next)
        order->batch_next->batch_prev = order->batch_prev;
    if (order->batch_prev)
        order->batch_prev->batch_next = order->batch_next;
    else
        pool->orders = order->batch_next;

    --active_count;
    order->state = RETIRED;
    history[(next(&retired_count) - 1) % RETIRED_CAP] = (struct retired_order){
        (uintptr_t)original, pool->id, order->generation, order->batch, order->snapshot.order_id
    };
    order_trace(&frame, order, "retired");
    unlock();
    free(order);
    evidence_send(&frame);
}

struct judge_pool *judge_destroy_begin(struct tpool *handle)
{
    struct event frame, lifecycle_frame, mp = {0};
    struct lifecycle_frames samples = {0};
    lock();
    struct judge_pool *pool = find_pool(handle);
    if (!pool->synced || pool->orders)
        stop_locked("infra", "destroy_before_retirement", "", pool->id, 0);
    lifecycle_observe(pool, BEFORE_DESTROY, &samples);
    pool->state = DESTROYING;
    api_begin(pool, DESTROY, &frame);
    lifecycle_pool_edge(&lifecycle_frame, pool, "destroy", "begin");
    if (multi_api) {
        for (const struct judge_pool *p = pools; p; p = p->next) {
            if (p->state == ACTIVE) {
                pool->survivor = p->id;
                pool->survivor_revision = p->membership_revision;
                break;
            }
        }
        multi_api(&mp, MULTI_DESTROY_ENTER, pool->id, pool->batch, 0, -1, 0, 0);
    }
    unlock();
    lifecycle_send(&samples);
    evidence_send(&frame);
    evidence_send(&lifecycle_frame);
    evidence_send(&mp);
    return pool;
}

void judge_destroy_end(struct judge_pool *pool)
{
    struct event frame, summary, lifecycle_frame, assessment, mp = {0};
    struct lifecycle_frames samples = {0};
    lock();
    api_end(pool, DESTROY, &frame);
    pool->state = DESTROYED;
    pool->handle = NULL;
    lifecycle_pool_edge(&lifecycle_frame, pool, "destroy", "end");
    if (multi_api)
        multi_api(&mp, MULTI_DESTROY_RETURN, pool->id, pool->batch, 0, -1, 0, 0);
    lifecycle_observe(pool, AFTER_DESTROY, &samples);
    lifecycle_destroy_summary(&assessment, pool, &samples);
    evidence_prepare(&summary, false, "pool",
                     ",\"pool\":%" PRIu64 ",\"workers\":%d,\"batches\":%" PRIu64
                     ",\"created\":%" PRIu64 ",\"started\":%" PRIu64
                     ",\"exited\":%" PRIu64 ",\"create_failed\":%" PRIu64
                     ",\"creating\":%" PRIu64 ",\"callers\":%zu",
                     pool->id, pool->workers, pool->batch - 1, pool->created, pool->started,
                     pool->exited, pool->failed, pool->creating, pool->caller_count);
    unlock();
    evidence_send(&frame);
    evidence_send(&lifecycle_frame);
    evidence_send(&mp);
    lifecycle_send(&samples);
    evidence_send(&assessment);
    evidence_send(&summary);
}

static uint64_t pending_threads;

void judge_finish(void)
{
    scenario_finish();
    if (lifecycle) {
        if (!judge_idle_wait_summary)
            evidence_failure();
        judge_idle_wait_summary();
    }
    struct event frame;
    lock();
    require_main();
    if (active_count || api_pool)
        stop_locked("infra", "incomplete_driver_cleanup", "", 0, 0);
    for (struct judge_pool *p = pools; p; p = p->next) {
        if (p->state != DESTROYED)
            stop_locked("infra", "missing_pool_destroy", "", p->id, 0);
    }
    finalizing = true;
    struct event capacity;
    evidence_prepare(&capacity, false, "registry_stats",
                     ",\"active_peak\":%zu,\"table_peak\":%zu,\"retired\":%" PRIu64
                     ",\"history_capacity\":%u,\"history_evictions\":%" PRIu64
                     ",\"recent_address_reuses\":%" PRIu64,
                     peak_active, active_capacity, retired_count, (unsigned)RETIRED_CAP,
                     retired_count > RETIRED_CAP ? retired_count - RETIRED_CAP : 0,
                     address_reuses);
    evidence_prepare(&frame, false, "final",
                     ",\"pools\":%" PRIu64 ",\"batches\":%" PRIu64
                     ",\"orders\":%" PRIu64 ",\"bowls\":%" PRIu64 ",\"hooks\":%" PRIu64
                     ",\"c3_failed\":%" PRIu64 ",\"c8_failed\":%" PRIu64
                     ",\"unknown_caller\":%" PRIu64 ",\"role_gap\":%" PRIu64
                     ",\"helper_error\":%s,\"trace_dropped\":%" PRIu64,
                     pool_ids, batches, verified_orders, verified_bowls, hooks, c3_fail,
                     c8_fail, unknown_caller, role_gap, helper_mistake ? "true" : "false",
                     evidence_trace_dropped());
    struct judge_pool *finished = NULL;
    struct thread_record *finished_threads = NULL;
    bool quiescent = !pending_threads;
    if (lifecycle) {
        quiescent = true;
        for (struct thread_record *t = threads; t; t = t->next) {
            if (!t->create_done || (t->create_ok && observe_task(t) != TASK_TERMINATED)) {
                quiescent = false;
                break;
            }
        }
        if (quiescent) {
            finished_threads = threads;
            threads = NULL;
        }
    }
    if (quiescent) {
        finished = pools;
        pools = NULL;
    }
    free(active);
    active = NULL;
    active_capacity = 0;
    unlock();
    while (finished_threads) {
        struct thread_record *next = finished_threads->next;
        if (finished_threads->pidfd >= 0)
            close(finished_threads->pidfd);
        free(finished_threads);
        finished_threads = next;
    }
    while (finished) {
        struct judge_pool *next_pool = finished->next;
        free(finished->callers);
        free(finished);
        finished = next_pool;
    }
    evidence_send(&capacity);
    evidence_send(&frame);
}

int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attrs,
                          void *(*start)(void *), void *arg);

static uint64_t pool_id(const struct judge_pool *pool)
{
    return pool ? pool->id : 0;
}

static void lifecycle_pool_edge(struct event *frame, const struct judge_pool *pool,
                                const char *phase, const char *edge)
{
    frame->length = 0;
    if (lifecycle)
        evidence_prepare(frame, false, "pool_lifecycle",
                         ",\"lifecycle_version\":1,\"pool\":%" PRIu64 ",\"workers\":%d"
                         ",\"phase\":\"%s\",\"edge\":\"%s\",\"state\":\"%s\"",
                         pool->id, pool->workers, phase, edge, pool_states[pool->state]);
}

static void lifecycle_thread(struct event *frame, const struct thread_record *record,
                             const char *action, enum api_phase phase, int error,
                             const char *proof)
{
    frame->length = 0;
    if (!lifecycle || finalizing)
        return;
    if (lifecycle_events == THREAD_EVIDENCE_CAP) {
        next(&lifecycle_dropped);
        return;
    }
    ++lifecycle_events;
    evidence_prepare(frame, false, "thread_lifecycle",
                     ",\"lifecycle_version\":1,\"thread\":%" PRIu64 ",\"pool\":%" PRIu64
                     ",\"creator\":%" PRIu64 ",\"actor\":%" PRIu64
                     ",\"origin\":\"%s\",\"phase\":\"%s\",\"action\":\"%s\""
                     ",\"error\":%d,\"detached\":%s,\"proof\":\"%s\"",
                     record ? record->id : 0, record ? pool_id(record->pool) : 0,
                     record ? record->creator : 0, identity ? identity->id : 0,
                     origin_names[record ? record->origin : UNKNOWN], phase_names[phase],
                     action, error, record && record->detached ? "true" : "false", proof);
}

static void lifecycle_issue(struct event *frame, struct judge_pool *pool, uint64_t thread,
                            enum lifecycle_issue issue)
{
    static const char *const checks[] = {"C1", "C1", "C1", "C3", "R12", "R12"};
    static const char *const reasons[] = {
        "creation_count", "late_create", "premature_termination", "fixed_member_cardinality",
        "post_destroy_live", "terminated_unreclaimed"
    };
    frame->length = 0;
    unsigned bit = 1U << issue;
    if (!lifecycle || finalizing || (pool->lifecycle_issues & bit))
        return;
    pool->lifecycle_issues |= bit;
    evidence_prepare(frame, false, "lifecycle_issue",
                     ",\"lifecycle_version\":1,\"pool\":%" PRIu64 ",\"thread\":%" PRIu64
                     ",\"check\":\"%s\",\"reason\":\"%s\"",
                     pool->id, thread, checks[issue], reasons[issue]);
}

static void save_lifecycle_frame(struct lifecycle_frames *frames, const struct event *frame)
{
    if (!frame->length)
        return;
    if (frames->count == sizeof(frames->records) / sizeof(*frames->records)) {
        next(&lifecycle_dropped);
        return;
    }
    frames->records[frames->count++] = *frame;
}

static void lifecycle_send(const struct lifecycle_frames *frames)
{
    for (size_t i = 0; i < frames->count; ++i)
        evidence_send(&frames->records[i]);
}

static bool pool_membership_known(const struct judge_pool *pool)
{
    return !pool->creating && !pool->creation_uncertain &&
           pool->init_created == (uint64_t)pool->workers + 1 && pool->created == pool->init_created &&
           !(pool->lifecycle_issues & ((1U << CREATE_COUNT) | (1U << LATE_CREATE) |
                                       (1U << PREMATURE_TERMINATION)));
}

/* The PID file descriptor pins one Linux task identity. Unlike a TID or
   pthread_t, it cannot resolve to a different thread when that task exits. */
static int open_lifetime_fd(void)
{
#if defined(SYS_pidfd_open) && defined(SYS_gettid)
    /* Older libc headers lack the kernel UAPI name PIDFD_THREAD. */
    return (int)syscall(SYS_pidfd_open, syscall(SYS_gettid), O_EXCL);
#else
    return -1;
#endif
}

static enum task_sample observe_task(const struct thread_record *record)
{
    if (record->terminated)
        return TASK_TERMINATED;
    if (record->pidfd < 0)
        return TASK_UNKNOWN;
    struct pollfd fd = {.fd = record->pidfd, .events = POLLIN};
#if defined(SYS_poll)
    int rc = (int)syscall(SYS_poll, &fd, (nfds_t)1, 0);
#else
    struct timespec immediate = {0, 0};
    int rc = (int)syscall(SYS_ppoll, &fd, (nfds_t)1, &immediate, NULL, 0);
#endif
    if (rc == 0)
        return TASK_LIVE;
    if (rc == 1 && (fd.revents & POLLIN) && !(fd.revents & (POLLNVAL | POLLERR)))
        return TASK_TERMINATED;
    return TASK_UNKNOWN;
}

static void release_lifetime_fd(struct thread_record *record)
{
    if (record->pidfd >= 0) {
        /* close(2) here is on a pidfd, and must not be a cancellation point
           while the Registry lock is held. */
        (void)syscall(SYS_close, record->pidfd);
        record->pidfd = -1;
        --lifetime_fds;
    }
}

static void lifecycle_observe(struct judge_pool *pool, enum termination_sample when,
                              struct lifecycle_frames *frames)
{
    if (!lifecycle)
        return;
    struct event item;
    for (struct thread_record *r = pool->threads; r; r = r->pool_next) {
        if (!r->create_ok || r->joined)
            continue;
        enum task_sample status = observe_task(r);
        if (status == TASK_TERMINATED && !r->terminated) {
            r->terminated = true;
            r->in_time = when != AFTER_DESTROY;
            lifecycle_thread(&item, r, "terminate", pool->phase, 0, "pidfd");
            save_lifecycle_frame(frames, &item);
            release_lifetime_fd(r);
        }
        if (when == BEFORE_DESTROY && status == TASK_TERMINATED) {
            lifecycle_issue(&item, pool, r->id, PREMATURE_TERMINATION);
            save_lifecycle_frame(frames, &item);
        } else if (when == AFTER_DESTROY && status == TASK_LIVE) {
            lifecycle_issue(&item, pool, r->id, POST_DESTROY_LIVE);
            save_lifecycle_frame(frames, &item);
        } else if (when == AFTER_DESTROY && status == TASK_TERMINATED && r->handle_valid && !r->reclaiming &&
                   r->detach_known && !r->detached) {
            lifecycle_issue(&item, pool, r->id, TERMINATED_UNRECLAIMED);
            save_lifecycle_frame(frames, &item);
        }
    }
}

static void lifecycle_destroy_summary(struct event *frame, struct judge_pool *pool,
                                      struct lifecycle_frames *frames)
{
    frame->length = 0;
    if (!lifecycle)
        return;
    struct event issue;
    if (!pool->creating && !pool->creation_uncertain &&
        pool->init_created != (uint64_t)pool->workers + 1) {
        lifecycle_issue(&issue, pool, 0, CREATE_COUNT);
        save_lifecycle_frame(frames, &issue);
    }
    bool fixed = pool_membership_known(pool) && pool->started == pool->created;
    uint64_t terminated = 0, joined = 0, detached = 0, reclaimed = 0, timely = 0;
    for (const struct thread_record *r = pool->threads; r; r = r->pool_next) {
        if (!r->create_ok)
            continue;
        fixed &= !r->early_exit_path;
        terminated += r->terminated;
        joined += r->joined;
        detached += r->detached;
        reclaimed += r->joined || (r->terminated && r->detached);
        const struct thread_record *first = r;
        /* A successful join by a member that is itself known to have
           terminated in time establishes the earlier join's ordering. */
        while (!first->in_time && first->joined && first->joined_by &&
               first->joined_by->pool == pool)
            first = first->joined_by;
        timely += first->in_time && (r->joined || (r->terminated && r->detached));
    }
    if (fixed && pool->member_callers > (uint64_t)pool->workers) {
        lifecycle_issue(&issue, pool, 0, MEMBER_CARDINALITY);
        save_lifecycle_frame(frames, &issue);
    }
    unsigned c1_issues = (1U << CREATE_COUNT) | (1U << LATE_CREATE) | (1U << PREMATURE_TERMINATION);
    unsigned r12_issues = (1U << POST_DESTROY_LIVE) | (1U << TERMINATED_UNRECLAIMED);
    const char *c1_status = pool->lifecycle_issues & c1_issues ? "violated" :
                            fixed ? "satisfied" : "unknown";
    const char *r12_status = pool->lifecycle_issues & r12_issues ? "violated" :
                             !pool->creating && timely == pool->created ? "satisfied" : "unknown";
    pool->timely_reclamation = strcmp(r12_status, "satisfied") == 0;
    evidence_prepare(frame, false, "lifecycle_summary",
                     ",\"lifecycle_version\":1,\"pool\":%" PRIu64 ",\"workers\":%d"
                     ",\"created\":%" PRIu64 ",\"init_created\":%" PRIu64 ",\"creating\":%" PRIu64
                     ",\"started\":%" PRIu64 ",\"exit_paths\":%" PRIu64 ",\"terminated\":%" PRIu64
                     ",\"joined\":%" PRIu64 ",\"detached\":%" PRIu64 ",\"reclaimed\":%" PRIu64
                     ",\"callers\":%" PRIu64 ",\"c1_status\":\"%s\",\"r12_status\":\"%s\""
                     ",\"thread_events_dropped\":%" PRIu64,
                     pool->id, pool->workers, pool->created, pool->init_created, pool->creating,
                     pool->started, pool->exited, terminated, joined, detached, reclaimed,
                     pool->member_callers, c1_status, r12_status, lifecycle_dropped);
}

static void dispose_thread(struct thread_record *thread)
{
    --pending_threads;
    free(thread);
}

static void thread_exit(void *arg)
{
    int previous = PTHREAD_CANCEL_DISABLE;
    if (lifecycle && pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous))
        evidence_failure();
    struct thread_record *record = arg;
    struct event frame = {0}, detail = {0}, issue = {0};
    lock();
    record->exited = true;
    if (record->pool) {
        next(&record->pool->exited);
        if (lifecycle) {
            next(&membership_revision);
            next(&record->pool->membership_revision);
            record->early_exit_path = record->pool->state == INITIALIZING || record->pool->state == ACTIVE;
            if (record->pool->state == DESTROYED)
                lifecycle_issue(&issue, record->pool, record->id, POST_DESTROY_LIVE);
        }
    }
    if (!finalizing)
        evidence_prepare(&frame, true, "thread_exit",
                         ",\"thread\":%" PRIu64 ",\"pool\":%" PRIu64,
                         record->id, pool_id(record->pool));
    if (lifecycle) {
        lifecycle_thread(&detail, record, "exit_path", record->pool ? record->pool->phase : IDLE, 0, "none");
    } else {
        identity = NULL;
        if (record->create_done)
            dispose_thread(record);
    }
    unlock();
    evidence_send(&issue);
    evidence_send(&detail);
    evidence_send(&frame);
    if (lifecycle && pthread_setcancelstate(previous, NULL))
        evidence_failure();
}

static void *trampoline(void *arg)
{
    struct thread_record *record = arg;
    void *result;
    identity = record;
    pthread_cleanup_push(thread_exit, record);
    struct event frame = {0}, detail;
    int previous = PTHREAD_CANCEL_DISABLE;
    if (lifecycle && pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous))
        evidence_failure();
    lock();
    bool watch = lifecycle && (record->pool || record->origin == HELPER) &&
                 lifetime_fds < LIFETIME_FD_CAP;
    if (watch)
        ++lifetime_fds;
    unlock();
    int fd = watch ? open_lifetime_fd() : -1;
    lock();
    if (fd < 0 && watch)
        --lifetime_fds;
    record->pidfd = fd;
    record->started = true;
    record->started_in_init = record->pool && record->pool->state == INITIALIZING;
    if (lifecycle && record->detach_known && !record->detached && !record->joined &&
        !record->reclamation_uncertain) {
        record->handle = pthread_self();
        record->handle_valid = true;
    }
    if (record->pool)
        next(&record->pool->started);
    if (!finalizing)
        evidence_prepare(&frame, true, "thread_start",
                         ",\"thread\":%" PRIu64 ",\"pool\":%" PRIu64,
                         record->id, pool_id(record->pool));
    lifecycle_thread(&detail, record, "start", record->pool ? record->pool->phase : IDLE, 0, "none");
    unlock();
    evidence_send(&frame);
    evidence_send(&detail);
    if (lifecycle && pthread_setcancelstate(previous, NULL))
        evidence_failure();
    result = record->start(record->arg);
    pthread_cleanup_pop(1);
    return result;
}

static int create_thread(pthread_t *thread, const pthread_attr_t *attrs,
                         void *(*start)(void *), void *arg, bool helper)
{
    int original_errno = errno;
    int cancellation = PTHREAD_CANCEL_DISABLE;
    if (lifecycle && pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancellation))
        evidence_failure();
    int detach_state = PTHREAD_CREATE_JOINABLE;
    bool detach_known = lifecycle && (!attrs || !pthread_attr_getdetachstate(attrs, &detach_state));
    struct thread_record *record = calloc(1, sizeof(*record));
    struct event frame = {0}, detail, issue = {0};
    lock();
    if (!record)
        stop_locked("infra", "thread_record_allocation", "", 0, 0);
    struct judge_pool *pool = NULL;
    enum origin who = helper ? HELPER : UNKNOWN;
    if (!helper && identity) {
        if (identity->origin == MAIN)
            pool = api_pool;
        else if (identity->origin == STUDENT)
            pool = identity->pool;
        else if (identity->origin == HELPER)
            who = HELPER;
        if (pool)
            who = STUDENT;
    }
    record->origin = who;
    record->pool = pool;
    record->start = start;
    record->arg = arg;
    record->id = next(&thread_ids);
    record->pidfd = -1;
    record->creator = identity ? identity->id : 0;
    record->create_phase = pool ? pool->phase : IDLE;
    record->detach_known = detach_known;
    record->detached = detach_known && detach_state == PTHREAD_CREATE_DETACHED;
    if (lifecycle) {
        if (record->id > THREAD_CAP)
            stop_locked("infra", "thread_history_capacity", "", pool_id(pool), 0);
        record->next = threads;
        threads = record;
        if (pool) {
            record->pool_next = pool->threads;
            pool->threads = record;
        }
    }
    next(&pending_threads);
    if (pool)
        next(&pool->creating);
    if (!finalizing)
        evidence_prepare(&frame, true, "thread_pending",
                         ",\"thread\":%" PRIu64 ",\"pool\":%" PRIu64
                         ",\"creator\":%" PRIu64 ",\"phase\":\"%s\",\"origin\":\"%s\"",
                         record->id, pool_id(pool), identity ? identity->id : 0,
                         phase_names[pool ? pool->phase : IDLE],
                         who == STUDENT ? "student" : who == HELPER ? "helper" : "unknown");
    lifecycle_thread(&detail, record, "create_begin", record->create_phase, 0, "none");
    unlock();
    evidence_send(&frame);
    evidence_send(&detail);

    if (lifecycle && pthread_setcancelstate(cancellation, NULL))
        evidence_failure();
    errno = original_errno;
    int error = __real_pthread_create(thread, attrs, trampoline, record);
    int real_errno = errno;

    if (lifecycle && pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancellation))
        evidence_failure();
    lock();
    if (pool) {
        --pool->creating;
        next(error ? &pool->failed : &pool->created);
        if (lifecycle && !error) {
            next(&membership_revision);
            next(&pool->membership_revision);
            if (record->create_phase != INIT)
                lifecycle_issue(&issue, pool, record->id, LATE_CREATE);
            else if (pool->state == INITIALIZING || record->started_in_init)
                next(&pool->init_created);
            else
                pool->creation_uncertain = true;
        }
    }
    frame.length = 0;
    if (!finalizing)
        evidence_prepare(&frame, true, "thread_created",
                         ",\"thread\":%" PRIu64 ",\"pool\":%" PRIu64 ",\"error\":%d",
                         record->id, pool_id(pool), error);
    record->create_done = true;
    record->create_ok = error == 0;
    if (lifecycle && !error && record->detach_known && !record->detached && !record->joined &&
        !record->reclamation_uncertain) {
        record->handle = *thread;
        record->handle_valid = true;
    }
    lifecycle_thread(&detail, record, error ? "create_failed" : "create_success",
                     record->create_phase, error, "none");
    if (!lifecycle && (error || record->exited))
        dispose_thread(record);
    unlock();
    evidence_send(&frame);
    evidence_send(&detail);
    evidence_send(&issue);
    if (lifecycle && pthread_setcancelstate(cancellation, NULL))
        evidence_failure();
    errno = real_errno;
    return error;
}

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attrs,
                          void *(*start)(void *), void *arg)
{
    return create_thread(thread, attrs, start, arg, false);
}

int judge_helper_create(pthread_t *thread, const pthread_attr_t *attrs,
                        void *(*start)(void *), void *arg)
{
    return create_thread(thread, attrs, start, arg, true);
}

static struct thread_record *find_joinable(pthread_t handle)
{
    struct thread_record *match = NULL;
    for (struct thread_record *r = threads; r; r = r->next) {
        /* A terminated joinable instance retains its valid handle until
           successful reclamation. Detached handles are never compared. */
        if (r->handle_valid && !r->reclaiming && r->handle == handle) {
            if (match)
                return NULL;
            match = r;
        }
    }
    return match;
}

static void sample_inside_destroy(void)
{
    if (identity != &main_record || !api_pool || api_pool->phase != DESTROY)
        return;
    struct lifecycle_frames samples = {0};
    lock();
    lifecycle_observe(api_pool, INSIDE_DESTROY, &samples);
    unlock();
    lifecycle_send(&samples);
}

enum reclaim_api { JOIN_THREAD, DETACH_THREAD, TRY_JOIN_THREAD, TIMED_JOIN_THREAD, CLOCK_JOIN_THREAD };

static int reclaim(enum reclaim_api api, pthread_t thread, void **result, clockid_t clock_id,
                   const struct timespec *deadline)
{
    switch (api) {
    case JOIN_THREAD: return pthread_join(thread, result);
    case DETACH_THREAD: return pthread_detach(thread);
    case TRY_JOIN_THREAD: return pthread_tryjoin_np(thread, result);
    case TIMED_JOIN_THREAD: return pthread_timedjoin_np(thread, result, deadline);
    case CLOCK_JOIN_THREAD: return pthread_clockjoin_np(thread, result, clock_id, deadline);
    }
    evidence_failure();
}

struct reclaim_attempt {
    struct thread_record *target;
    bool asynchronous;
};

static void cancelled_reclamation(void *context)
{
    const struct reclaim_attempt *attempt = context;
    if (!attempt->target)
        return;
    lock();
    /* A deferred cancellation of Join leaves the target joinable.
       An asynchronous cancellation can occur after real reclamation
       and before the return observation, so retire the raw mapping. */
    if (attempt->asynchronous) {
        attempt->target->handle_valid = false;
        attempt->target->reclamation_uncertain = true;
    }
    attempt->target->reclaiming = false;
    unlock();
}

/* Keep the handle lookup outside the cancellation cleanup's setjmp scope. */
static int reclaim_with_cleanup(enum reclaim_api api, pthread_t thread, void **result,
                                clockid_t clock_id, const struct timespec *deadline,
                                struct reclaim_attempt *attempt, int *cancellation)
{
    int entry_errno = errno;
    int error, real_errno;
    pthread_cleanup_push(cancelled_reclamation, attempt);
    if (pthread_setcancelstate(*cancellation, NULL))
        evidence_failure();
    errno = entry_errno;
    error = reclaim(api, thread, result, clock_id, deadline);
    real_errno = errno;
    if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, cancellation))
        evidence_failure();
    pthread_cleanup_pop(0);
    errno = real_errno;
    return error;
}

static int observe_reclamation(enum reclaim_api api, pthread_t thread, void **result,
                               clockid_t clock_id, const struct timespec *deadline)
{
    bool join = api != DETACH_THREAD;
    if (!lifecycle)
        return reclaim(api, thread, result, clock_id, deadline);
    int entry_errno = errno;
    int cancellation, type;
    if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancellation) ||
        pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, &type) ||
        pthread_setcanceltype(type, NULL))
        evidence_failure();
    lock();
    struct thread_record *record = find_joinable(thread);
    if (record)
        record->reclaiming = true;
    unlock();

    struct reclaim_attempt attempt = {record, type == PTHREAD_CANCEL_ASYNCHRONOUS};
    errno = entry_errno;
    int error = reclaim_with_cleanup(api, thread, result, clock_id, deadline, &attempt, &cancellation);
    int real_errno = errno;

    struct event frame, issue = {0};
    lock();
    struct judge_pool *pool = record ? record->pool : NULL;
    if (record)
        record->reclaiming = false;
    if (record && error == 0) {
        record->handle_valid = false;
        if (join) {
            record->joined = true;
            record->joined_by = identity;
            record->terminated = true;
            release_lifetime_fd(record);
            if (pool && (pool->state == INITIALIZING || pool->state == ACTIVE)) {
                record->in_time = true;
                lifecycle_issue(&issue, pool, record->id, PREMATURE_TERMINATION);
            } else if (pool && identity == &main_record && api_pool == pool &&
                       pool->state == DESTROYING) {
                record->in_time = true;
            }
        } else {
            record->detach_known = true;
            record->detached = true;
        }
    }
    lifecycle_thread(&frame, record, join ? "join" : "detach", pool ? pool->phase : IDLE,
                     error, join && record && !error ? "pthread_join" : "none");
    unlock();
    evidence_send(&frame);
    evidence_send(&issue);
    if (error == 0)
        sample_inside_destroy();
    if (pthread_setcancelstate(cancellation, NULL))
        evidence_failure();
    errno = real_errno;
    return error;
}

int judge_student_pthread_join(pthread_t thread, void **result)
{
    return observe_reclamation(JOIN_THREAD, thread, result, CLOCK_MONOTONIC, NULL);
}

int judge_student_pthread_detach(pthread_t thread)
{
    return observe_reclamation(DETACH_THREAD, thread, NULL, CLOCK_MONOTONIC, NULL);
}

int judge_student_pthread_tryjoin_np(pthread_t thread, void **result)
{
    return observe_reclamation(TRY_JOIN_THREAD, thread, result, CLOCK_MONOTONIC, NULL);
}

int judge_student_pthread_timedjoin_np(pthread_t thread, void **result, const struct timespec *deadline)
{
    return observe_reclamation(TIMED_JOIN_THREAD, thread, result, CLOCK_REALTIME, deadline);
}

int judge_student_pthread_clockjoin_np(pthread_t thread, void **result, clockid_t clock_id,
                                      const struct timespec *deadline)
{
    return observe_reclamation(CLOCK_JOIN_THREAD, thread, result, clock_id, deadline);
}

static void remember_caller(struct judge_pool *pool, uint64_t id)
{
    for (size_t i = 0; i < pool->caller_count; ++i) {
        if (pool->callers[i] == id)
            return;
    }
    if (pool->caller_count == pool->caller_capacity) {
        if (pool->caller_capacity > SIZE_MAX / sizeof(*pool->callers) / 2)
            stop_locked("infra", "caller_capacity", "", pool->id, 0);
        size_t capacity = pool->caller_capacity ? pool->caller_capacity * 2 : 8;
        uint64_t *callers = realloc(pool->callers, capacity * sizeof(*callers));
        if (!callers)
            stop_locked("infra", "caller_allocation", "", pool->id, 0);
        pool->callers = callers;
        pool->caller_capacity = capacity;
    }
    pool->callers[pool->caller_count++] = id;
}

static struct retired_order retired_identity(const Order *original)
{
    if (original) {
        struct retired_order match = {0};
        for (size_t i = 0; i < RETIRED_CAP; ++i) {
            if (history[i].address == (uintptr_t)original &&
                history[i].generation > match.generation)
                match = history[i];
        }
        return match;
    }
    return (struct retired_order){0};
}

static const char *caller_status(struct judge_order *order, uint64_t target)
{
    if (identity && order)
        remember_caller(order->pool, identity->id);
    if (identity && identity->origin == HELPER) {
        helper_mistake = true;
        return "ta_helper";
    }
    if (identity && identity->origin == MAIN) {
        next(&c3_fail);
        return "main";
    }
    if (!identity || !identity->pool || !target) {
        next(&unknown_caller);
        return "unknown";
    }
    if (identity->pool->id != target) {
        next(&c3_fail);
        return "foreign";
    }
    if (lifecycle && !identity->cooked) {
        identity->cooked = true;
        next(&identity->pool->member_callers);
    }
    next(&role_gap);
    return "same_pool_role_unknown";
}

static struct hook_count *hook_slot(struct judge_order *order, enum hook_kind kind, int bowl)
{
    switch (kind) {
    case NOODLE: return &order->bowls[bowl].noodle;
    case SOUP: return &order->soup;
    case TOPPING: return &order->bowls[bowl].topping;
    case SERVE: return &order->bowls[bowl].serve;
    default: stop_locked("infra", "invalid_hook_kind", "", order->pool->id, order->generation);
    }
}

static void hook_identity(struct event *frame, bool trace, const char *type,
                          struct invocation call, uint64_t target, uint64_t gen, uint64_t batch,
                          const char *c3, const char *c8, const char *check,
                          const char *cause, uint64_t count, uint64_t pending,
                          unsigned missing, bool wrong, const uint64_t supplied[3])
{
    evidence_prepare(frame, trace, type,
                     ",\"pool\":%" PRIu64 ",\"generation\":%" PRIu64 ",\"batch\":%" PRIu64
                     ",\"order\":%d,\"thread\":%" PRIu64 ",\"caller_pool\":%" PRIu64
                     ",\"hook\":\"%s\",\"bowl\":%d,\"invocation\":%" PRIu64
                     ",\"c3\":\"%s\",\"c8\":\"%s\",\"check\":\"%s\",\"cause\":\"%s\""
                     ",\"entered\":%" PRIu64 ",\"already_in_flight\":%" PRIu64
                     ",\"missing_markers\":%u,\"wrong_input\":%s"
                     ",\"n\":\"%016" PRIx64 "\",\"s\":\"%016" PRIx64 "\",\"t\":\"%016" PRIx64 "\"",
                     target, gen, batch, call.order_id, identity ? identity->id : 0,
                     identity ? pool_id(identity->pool) : 0, hook_names[call.kind],
                     call.bowl, call.id, c3, c8, check, cause, count, pending, missing,
                     wrong ? "true" : "false", supplied ? supplied[0] : 0,
                     supplied ? supplied[1] : 0, supplied ? supplied[2] : 0);
}

struct invocation judge_hook_enter(enum hook_kind kind, const Order *original,
                                   int bowl, const uint64_t supplied[3])
{
    lock();
    struct judge_order *order = find_order(original);
    struct retired_order old = order ? (struct retired_order){0} : retired_identity(original);
    uint64_t target = order ? order->pool->id : old.pool;
    uint64_t gen = order ? order->generation : old.generation;
    uint64_t batch = order ? order->batch : old.batch;
    struct invocation call = {
        .order = order, .id = next(&hooks), .bowl = bowl, .kind = kind,
        .order_id = order ? order->snapshot.order_id : old.generation ? old.order_id : -1
    };
    const char *c3 = caller_status(order, target);
    const char *c8 = "snapshot_ok";
    const char *check = "";
    const char *cause = "none";
    uint64_t count = 0, pending = 0;
    unsigned missing = 0;
    bool wrong = false;

    if ((!order && old.generation) || (order && order->pool->synced)) {
        c8 = "lifetime_only";
        check = HW4_CHECK_POST_SYNC_ACCESS;
        cause = "student";
    } else if (!order) {
        /* Once history has wrapped, an unmatched address may be an evicted
           retired order. Avoid turning uncertain post-sync access into a C8 failure. */
        if (original && retired_count > RETIRED_CAP) {
            c8 = "unknown_address_history_limited";
            cause = "uncertain";
        } else {
            c8 = "unregistered";
            next(&c8_fail);
            cause = "student";
        }
    } else if (!metadata_valid(order)) {
        c8 = "changed_metadata";
        next(&c8_fail);
        cause = "student";
    } else if (kind != SOUP && (bowl < 0 || bowl >= order->snapshot.num_bowls)) {
        check = kind == SERVE ? "R4" : "R2";
        cause = "student";
    } else if (strcmp(c3, "ta_helper") != 0) {
        call.index = kind == SOUP ? order->snapshot.soup_type : bowl;
        call.count = hook_slot(order, kind, bowl);
        pending = call.count->entered - call.count->completed;
        count = next(&call.count->entered);
        next(&order->pool->in_flight);
        if (count > 1)
            check = kind == SOUP ? "R1" : kind == SERVE ? "R4" : "R2";
        if (kind == SERVE) {
            const struct bowl *b = &order->bowls[bowl];
            const struct hook_count *ingredients[] = {&b->noodle, &order->soup, &b->topping};
            for (unsigned i = 0; i < 3; ++i) {
                if (!ingredients[i]->completed)
                    missing |= 1U << i;
                else if (ingredients[i]->value != supplied[i])
                    wrong = true;
                call.supplied[i] = supplied[i];
            }
            call.unverified_inputs = wrong ? 0 : missing;
            call.soup_type = order->snapshot.soup_type;
        }
    }
    if (strcmp(c3, "ta_helper") == 0)
        cause = "infra";
    bool issue = strcmp(cause, "none") || *check || wrong || missing ||
                 strcmp(c3, "same_pool_role_unknown");
    struct event frame;
    hook_identity(&frame, !issue, issue ? "hook_issue" : "hook_enter", call, target, gen, batch,
                  c3, c8, check, cause, count, pending, missing, wrong, supplied);
    /* Only the first validated invocation for this ingredient may consume
       a gate, even if a duplicate reaches the control point first. */
    call.pool = target;
    call.batch = batch;
    call.generation = gen;
    call.thread = identity ? identity->id : 0;
    if (strcmp(c3, "same_pool_role_unknown") == 0 && count == 1)
        call.gate_caller = call.thread;
    unlock();
    evidence_send(&frame);
    if (strcmp(cause, "none") != 0)
        _Exit(strcmp(cause, "infra") == 0 ? 121 : 120);
    return call;
}

void judge_hook_complete(struct invocation call, uint64_t value)
{
    /* Only a premature Serve is missing canonical ingredient values here.
       The valid path reuses values produced by the three actual hooks. */
    bool wrong = false;
    if (call.unverified_inputs) {
        const int indices[] = {call.bowl, call.soup_type, call.bowl};
        for (unsigned i = 0; i < 3; ++i) {
            if ((call.unverified_inputs & (1U << i)) &&
                call.supplied[i] != compute_ingredient(ingredient_seed(
                    (enum ingredient_domain)i, (uint32_t)call.order_id, (uint32_t)indices[i]))) {
                wrong = true;
                break;
            }
        }
    }

    struct event issue = {0}, progress_frame, frame, mp = {0};
    progress_frame.length = 0;
    lock();
    struct judge_order *order = call.order;
    if (!metadata_valid(order))
        stop_locked("student", "hook_completion_metadata", "C8", order->pool->id, order->generation);
    if (wrong)
        evidence_prepare(&issue, false, "order_issue",
                         ",\"pool\":%" PRIu64 ",\"order\":%d,\"generation\":%" PRIu64
                         ",\"batch\":%" PRIu64
                         ",\"check\":\"R5\",\"reason\":\"noncanonical_input\",\"bowl\":%d",
                         order->pool->id, call.order_id, order->generation, order->batch, call.bowl);
    if (call.kind == SERVE) {
        order->snapshot.result[call.bowl] = value;
        if (!call.count->completed)
            --order->pool->unserved;
    }
    --order->pool->in_flight;
    call.count->value = value;
    next(&call.count->completed);
    progress_complete(&progress_frame, call);
    if (multi_completion)
        multi_completion(&mp, call);
    evidence_prepare(&frame, true, "hook_pre_return",
                     ",\"pool\":%" PRIu64 ",\"generation\":%" PRIu64 ",\"batch\":%" PRIu64
                     ",\"order\":%d,\"thread\":%" PRIu64
                     ",\"hook\":\"%s\",\"bowl\":%d,\"invocation\":%" PRIu64
                     ",\"value\":\"%016" PRIx64 "\"",
                     order->pool->id, order->generation, order->batch, call.order_id,
                     identity ? identity->id : 0, hook_names[call.kind], call.bowl, call.id, value);
    unlock();
    evidence_send(&issue);
    evidence_send(&progress_frame);
    evidence_send(&mp);
    evidence_send(&frame);
}
